/*
Flash command:
~/.local/bin/esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 write_flash -z \
  0x0 esp32_voltage_generator.ino.bootloader.bin \
  0x8000 esp32_voltage_generator.ino.partitions.bin \
  0x10000 esp32_voltage_generator.ino.bin
*/

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <SPI.h>
#include <esp_timer.h>

// The TFT shares the Feather's SPI bus (same SCK pin as the Nano link). Set to 0 to skip every
// TFT access, so SCK only toggles for real SPI commands (use when scoping the clock).
#define TFT_ENABLED 1

// Diagnostic: after boot, clock SPI back-to-back for DIAG_BURST_MS so SCK is a steady 1 MHz square
// wave for scoping, and print the SPI pins in use. Set to 0 for normal operation.
#define DIAG_SPI_BURST 0
#define DIAG_BURST_MS 15000

// Diagnostic: hold chip select active for this many extra ms after every SPI transfer so a slow or
// untriggered scope can see it (a 1-byte transfer is only tens of us). 0 = normal operation.
#define DIAG_CS_STRETCH_MS 0

Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);

// SPI pin definitions
#define NANO_CS_PIN 12 // chip select (pins 5/6 are Bank 1 I2C)
#define CS_ACTIVE_LEVEL HIGH // CS is HIGH while an SPI message is sent, LOW otherwise
#define RST_PIN 11 // reset
#define RST_ACTIVE_LEVEL HIGH // PSEC6 RESET: pull high, then low (design doc section 6, Clock Test)

// ── I2C bus pin definitions ───────────────────────────────────────────────────
#define BANK0_SDA 3
#define BANK0_SCL 4

#define BANK1_SDA 5
#define BANK1_SCL 6

#define BANK2_SDA 9  // Bit-bang I2C
#define BANK2_SCL 10  // Bit-bang I2C

// ── I2C bus objects (hardware only for banks 0 & 1) ──────────────────────────
TwoWire* const i2cHW[2] = { &Wire, &Wire1 };

// ── DAC70501 I2C addresses ────────────────────────────────────────────────────
const uint8_t DAC_ADDR[4] = { 0x48, 0x49, 0x4A, 0x4B };

// ── DAC70501 registers ────────────────────────────────────────────────────────
const uint8_t REG_SYNC = 0x02;    // 0x01 is the read-only DEVID register
const uint8_t REG_CONFIG = 0x03;  //0x02;
const uint8_t REG_GAIN = 0x04;
const uint8_t REG_TRIGGER = 0x05;
const uint8_t REG_DAC = 0x08;

// ── DAC count ─────────────────────────────────────────────────────────────────
const uint8_t NUM_BANKS = 3;
const uint8_t DACS_PER_BANK = 4;
const uint8_t TOTAL_DACS = NUM_BANKS * DACS_PER_BANK;  // 12

// =============================================================================
//  Bit-bang I2C for Bank 2  (no library, ESP32-safe)
// =============================================================================

#define SW_HALF_PERIOD_US 5  // 5 µs half-period → ~100 kHz

#define SDA_HIGH() pinMode(BANK2_SDA, INPUT)
#define SDA_LOW() \
  do { \
    digitalWrite(BANK2_SDA, LOW); \
    pinMode(BANK2_SDA, OUTPUT); \
  } while (0)
#define SCL_HIGH() pinMode(BANK2_SCL, INPUT)
#define SCL_LOW() \
  do { \
    digitalWrite(BANK2_SCL, LOW); \
    pinMode(BANK2_SCL, OUTPUT); \
  } while (0)
#define SDA_READ() digitalRead(BANK2_SDA)

void sw_init() { // serial writing initialization
  digitalWrite(BANK2_SDA, LOW);
  digitalWrite(BANK2_SCL, LOW);
  SDA_HIGH();
  SCL_HIGH();
}

void sw_start() {
  SDA_HIGH();
  delayMicroseconds(SW_HALF_PERIOD_US);
  SCL_HIGH();
  delayMicroseconds(SW_HALF_PERIOD_US);
  SDA_LOW();
  delayMicroseconds(SW_HALF_PERIOD_US);
  SCL_LOW();
  delayMicroseconds(SW_HALF_PERIOD_US);
}

void sw_stop() {
  SDA_LOW();
  delayMicroseconds(SW_HALF_PERIOD_US);
  SCL_HIGH();
  delayMicroseconds(SW_HALF_PERIOD_US);
  SDA_HIGH();
  delayMicroseconds(SW_HALF_PERIOD_US);
}

bool sw_writeByte(uint8_t data) {
  for (int i = 7; i >= 0; i--) {
    if (data & (1 << i)) {
      SDA_HIGH();
    } else {
      SDA_LOW();
    }
    delayMicroseconds(SW_HALF_PERIOD_US);
    SCL_HIGH();
    delayMicroseconds(SW_HALF_PERIOD_US);
    SCL_LOW();
    delayMicroseconds(SW_HALF_PERIOD_US);
  }
  SDA_HIGH();
  delayMicroseconds(SW_HALF_PERIOD_US);
  SCL_HIGH();
  delayMicroseconds(SW_HALF_PERIOD_US);
  bool ack = (SDA_READ() == LOW);
  SCL_LOW();
  delayMicroseconds(SW_HALF_PERIOD_US);
  return ack;
}

bool sw_writeReg(uint8_t addr, uint8_t reg, uint16_t value) {
  sw_start();
  bool ok = true; // ok will be false if one of the following lines fails
  ok &= sw_writeByte((addr << 1) | 0x00); // address is 7bits, but we received 8 bits, so must shift left 1 bit
  // LSB is filled with 0. it's the R/W bit. 0=write, 1=read
  // | 0x00 puts a write bit, 0x01 puts a read bit
  // we don't actually need 0x00, it's redudant here
  ok &= sw_writeByte(reg);
  ok &= sw_writeByte((uint8_t)(value >> 8)); // writes the high half (most significant 8 bits)
  ok &= sw_writeByte((uint8_t)(value & 0xFF)); // writes the low half (least sig 8 bits)
  sw_stop();
  return ok;
}

bool sw_probe(uint8_t addr) {
  sw_start();
  bool ack = sw_writeByte((addr << 1) | 0x00);
  sw_stop();
  return ack;
}

// =============================================================================
//  Unified low-level I2C write (all 3 banks)
// =============================================================================

bool dacWriteReg(uint8_t bank, uint8_t chip, uint8_t reg, uint16_t value) {
  if (bank == 2) {
    return sw_writeReg(DAC_ADDR[chip], reg, value);
  } else {
    TwoWire* bus = i2cHW[bank];
    bus->beginTransmission(DAC_ADDR[chip]);
    bus->write(reg);
    bus->write((uint8_t)(value >> 8));
    bus->write((uint8_t)(value & 0xFF));
    return (bus->endTransmission() == 0);
  }
}

// =============================================================================
//  Chip initialisation & Voltage Helpers
// =============================================================================

bool dacInit(uint8_t bank, uint8_t chip) {
  bool ok = true;
  ok &= dacWriteReg(bank, chip, REG_TRIGGER, 0x000A);
  delay(1);
  ok &= dacWriteReg(bank, chip, REG_SYNC, 0x0000);
  ok &= dacWriteReg(bank, chip, REG_CONFIG, 0x0000);
  ok &= dacWriteReg(bank, chip, REG_GAIN, 0x0001);
  ok &= dacWriteReg(bank, chip, REG_DAC, 0x0000);
  return ok;
}

float codeToVoltage(uint16_t code) {
  return ((float)code / 65536.0f) * 5.0f;
}

// =============================================================================
//  Level-shifter rails (two SN74LVC245A, one fixed each way), driven by DAC channels 10-12
//  (board labels; the code below uses 0-based indexes, so these are indexes 9-11)
// =============================================================================
// channel 12 (index 11) = 0 V: GND of both chips, DIR of the RX chip (low = B->A), both OE pins (low = enabled)
// channel 11 (index 10) = 2.5 V: VCC of the TX chip (Feather -> chip), also its DIR (high = A->B)
// channel 10 (index 9)  = 3.3 V: VCC of the RX chip (chip -> Feather)
const uint16_t LS_GND_CODE = 0;
const uint16_t LS_TX_VCC_CODE = 0x8000; // 2.5 V
const uint16_t LS_RX_VCC_CODE = 43254;  // 3.3 V

// channel 9 (index 8) = SPI target reset, active low: idles at 2.5 V, pulsed to 0 V by CMD_CH9_RST
const uint16_t CH9_IDLE_CODE = 0x8000; // 2.5 V
const uint8_t CH9_BANK = 2;
const uint8_t CH9_CHIP = 0;
const uint16_t CH9_RST_MAX_MS = 60000;

void levelShifterInit() {
  dacWriteReg(CH9_BANK, CH9_CHIP, REG_DAC, CH9_IDLE_CODE);
  dacWriteReg(2, 3, REG_DAC, LS_GND_CODE);
  dacWriteReg(2, 2, REG_DAC, LS_TX_VCC_CODE);
  dacWriteReg(2, 1, REG_DAC, LS_RX_VCC_CODE);
}

// =============================================================================
//  Trigger-out input (arrives through the RX level shifter on an adjustable pin)
// =============================================================================
volatile uint32_t trigCount = 0;
volatile uint32_t trigMillis = 0;
uint32_t trigReported = 0; // last count printed to the GUI
int8_t trigPin = -1; // -1 = disabled

// Debounce: a wire touched to a source (or a noisy line) chatters, producing many rising edges
// in a burst. An edge only counts if no edge was seen in the previous trigHoldoffUs, and every
// edge restarts that quiet period, so a whole burst counts once.
volatile uint32_t trigHoldoffUs = 50000;
volatile int64_t trigLastEdgeUs = 0;

void IRAM_ATTR trigIsr() {
  int64_t now = esp_timer_get_time();
  bool quiet = (now - trigLastEdgeUs) >= (int64_t)trigHoldoffUs;
  trigLastEdgeUs = now;
  if (quiet) {
    trigCount++;
    trigMillis = millis();
  }
}

// Only the Feather's free logic pins: D13 and A0-A5. (5, 6, 9-12 are the I2C banks, RESET and
// chip select, and the SPI pins are taken.)
bool trigPinAllowed(uint8_t pin) {
  return pin == 13 || pin == A0 || pin == A1 || pin == A2 || pin == A3 || pin == A4 || pin == A5;
}

// pin 0 disables the trigger input; holdoffMs is the debounce quiet period (0 = count every edge)
void setTrigPin(uint8_t pin, uint16_t holdoffMs) {
  if (trigPin >= 0) detachInterrupt(trigPin);
  trigPin = -1;
  trigCount = 0; // every selection (and every GUI connect) starts a fresh count
  trigMillis = 0;
  trigReported = 0;
  trigHoldoffUs = (uint32_t)holdoffMs * 1000UL;
  trigLastEdgeUs = esp_timer_get_time() - (int64_t)trigHoldoffUs; // so the first edge counts
  if (pin == 0 || !trigPinAllowed(pin)) return;
  pinMode(pin, INPUT_PULLDOWN); // a floating input picks up noise and false-triggers
  attachInterrupt(pin, trigIsr, RISING);
  trigPin = pin;
}

// =============================================================================
//  Setup
// =============================================================================

void setup() {
  Serial.begin(115200);

  // Initialize the custom CS pin as an output
  pinMode(NANO_CS_PIN, OUTPUT);

  // CS idles inactive (LOW); it is raised only while a message is sent
  digitalWrite(NANO_CS_PIN, !CS_ACTIVE_LEVEL);

  // Reset line idles inactive
  pinMode(RST_PIN, OUTPUT);
  digitalWrite(RST_PIN, !RST_ACTIVE_LEVEL);

  // Initialize the main SPI bus
  SPI.begin();

  // Power on the TFT rail and backlight
  pinMode(TFT_I2C_POWER, OUTPUT);
  digitalWrite(TFT_I2C_POWER, HIGH);
  delay(10);

  pinMode(TFT_BACKLITE, OUTPUT);
  digitalWrite(TFT_BACKLITE, HIGH);

#if TFT_ENABLED
  // Init display: 135x240, landscape
  tft.init(135, 240);
  tft.setRotation(1);
  tft.fillScreen(ST77XX_BLACK);

  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(2);
  tft.setCursor(0, 0);
  tft.println("Initializing...");
#endif

  // Hardware I2C buses
  Wire.begin(BANK0_SDA, BANK0_SCL);
  Wire1.begin(BANK1_SDA, BANK1_SCL);
  Wire.setClock(400000UL);
  Wire1.setClock(400000UL);

  // Bit-bang I2C bus (Bank 2)
  sw_init();

  // Scan and init all DACs silently
  for (uint8_t bank = 0; bank < NUM_BANKS; bank++) {
    for (uint8_t chip = 0; chip < DACS_PER_BANK; chip++) {
      if (bank == 2) {
        if (sw_probe(DAC_ADDR[chip])) dacInit(bank, chip);
      } else {
        i2cHW[bank]->beginTransmission(DAC_ADDR[chip]);
        if (i2cHW[bank]->endTransmission() == 0) {
          dacInit(bank, chip);
        }
      }
    }
  }

  // Bring up the level-shifter rails so SPI and trigger work without the GUI
  levelShifterInit();

#if TFT_ENABLED
  tft.fillScreen(ST77XX_BLACK);
  tft.setCursor(0, 0);
  tft.println("Ready to receive.");
#endif

#if DIAG_SPI_BURST
  Serial.printf("DIAG: SPI pins SCK=%d MOSI=%d MISO=%d CS=%d TFT=%d\n", SCK, MOSI, MISO, NANO_CS_PIN, TFT_ENABLED);
  Serial.printf("DIAG: 1 MHz SPI burst for %d ms starting now\n", DIAG_BURST_MS);
  SPI.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
  uint32_t diagStart = millis();
  while (millis() - diagStart < DIAG_BURST_MS) SPI.transfer(0xAA);
  SPI.endTransaction();
  Serial.println("DIAG: burst done");
#endif
}

// =============================================================================
//  SPI communication
// =============================================================================
const uint8_t SPI_MAX_BYTES = 8;

// Sends `count` bytes in one chip-select assertion and prints each byte shifted
// back as "RX: XX" for the GUI.
void spiTransfer(const uint8_t *data, uint8_t count) {
  // Send data at 1MHz, MSBFIRST, SPI_MODE0
  SPI.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
  digitalWrite(NANO_CS_PIN, CS_ACTIVE_LEVEL);

  for (uint8_t i = 0; i < count; i++) {
    uint8_t rx = SPI.transfer(data[i]);
    Serial.print("RX: ");
    Serial.println(rx, HEX); // newline after each byte
  }

#if DIAG_CS_STRETCH_MS
  delay(DIAG_CS_STRETCH_MS);
#endif
  digitalWrite(NANO_CS_PIN, !CS_ACTIVE_LEVEL);
  SPI.endTransaction();
}

// Pulses the chip RESET pin for `ms` (1 to 60000)
void pulseReset(uint16_t ms) {
  if (ms < 1) ms = 1;
  if (ms > 60000) ms = 60000;
  digitalWrite(RST_PIN, RST_ACTIVE_LEVEL);
  delay(ms);
  digitalWrite(RST_PIN, !RST_ACTIVE_LEVEL);
}

// Drives channel 9 (SPI target reset, active low) to 0 V for `ms`, then back to 2.5 V
void pulseCh9Reset(uint16_t ms) {
  if (ms < 1) ms = 1;
  if (ms > CH9_RST_MAX_MS) ms = CH9_RST_MAX_MS;
  dacWriteReg(CH9_BANK, CH9_CHIP, REG_DAC, 0);
  showDacUpdate(CH9_BANK * DACS_PER_BANK + CH9_CHIP, REG_DAC, 0);
  delay(ms);
  dacWriteReg(CH9_BANK, CH9_CHIP, REG_DAC, CH9_IDLE_CODE);
  showDacUpdate(CH9_BANK * DACS_PER_BANK + CH9_CHIP, REG_DAC, CH9_IDLE_CODE);
}

// =============================================================================
//  Command handling
// =============================================================================
// Every GUI command starts with a command byte:
//   CMD_DAC: 00 bank dac_addr reg value_hi value_lo   (6 bytes)
//   CMD_RST: 01 ms_hi ms_lo  (hold RST_PIN active for ms)  (3 bytes)
//   CMD_SPI: 02 count byte0 .. byte(count-1)          (2 + count bytes)
//   CMD_TRIG: 03 pin holdoff_hi holdoff_lo  (GPIO for trigger-out, 0 = disabled; debounce ms)  (4 bytes)
//   CMD_CH9_RST: 04 ms_hi ms_lo  (hold channel 9 low for ms, then back to 2.5 V)  (3 bytes)
const uint8_t CMD_DAC = 0x00;
const uint8_t CMD_RST = 0x01;
const uint8_t CMD_SPI = 0x02;
const uint8_t CMD_TRIG = 0x03;
const uint8_t CMD_CH9_RST = 0x04;

void showDacUpdate(uint8_t channel, uint8_t reg, uint16_t code) {
#if !TFT_ENABLED
  return;
#endif
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextSize(3);

  // Row 1: DAC number, plus ON/OFF when this was a power-down write
  tft.setTextColor(ST77XX_CYAN);
  tft.setCursor(0, 20);
  tft.print("DAC: ");
  tft.setTextColor(ST77XX_WHITE);
  tft.print(channel + 1); // the board labels channels 1-12

  if (reg == REG_CONFIG) {
    if (code & 0x0001) {
      tft.setTextColor(ST77XX_RED);
      tft.println(" OFF");
    } else {
      tft.setTextColor(ST77XX_GREEN);
      tft.println(" ON");
    }
  }

  // Row 2: Voltage (only meaningful for a DAC data write)
  if (reg == REG_DAC) {
    tft.setTextColor(ST77XX_CYAN);
    tft.setCursor(0, 70);
    tft.println("VOLTAGE:");
    tft.setTextColor(ST77XX_WHITE);
    tft.setCursor(0, 100);
    tft.print(codeToVoltage(code), 4);
    tft.print(" V");
  }
}

void handleDacCommand(const uint8_t *msg) {
  uint8_t bank = msg[1];
  uint8_t addr = msg[2];
  uint8_t reg = msg[3];
  uint16_t code = ((uint16_t)msg[4] << 8) | msg[5];

  uint8_t chip = addr - DAC_ADDR[0];
  if (bank >= NUM_BANKS || addr < DAC_ADDR[0] || chip >= DACS_PER_BANK) return; // malformed
  if (reg != REG_SYNC && reg != REG_CONFIG && reg != REG_GAIN && reg != REG_TRIGGER && reg != REG_DAC) return;

  dacWriteReg(bank, chip, reg, code);
  showDacUpdate(bank * DACS_PER_BANK + chip, reg, code);
}

void handleSpiCommand(const uint8_t *msg) {
  spiTransfer(&msg[2], msg[1]);
}

const uint8_t MAX_MSG_LEN = 2 + SPI_MAX_BYTES;

void loop() {
#if DIAG_SPI_BURST
  static uint32_t diagLast = 0;
  if (millis() - diagLast >= 1000) { // repeat so a serial capture started at any time catches it
    diagLast = millis();
    Serial.printf("DIAG: SPI pins SCK=%d MOSI=%d MISO=%d CS=%d TFT=%d\n", SCK, MOSI, MISO, NANO_CS_PIN, TFT_ENABLED);
  }
#endif
  static uint8_t msg[MAX_MSG_LEN];
  static uint8_t have = 0; // bytes of the current message received so far
  static uint8_t need = 0; // total length of the current message (0 = not known yet)

  uint32_t count = trigCount;
  if (count != trigReported) {
    trigReported = count;
    Serial.print("TRIG: ");
    Serial.print(count);
    Serial.print(" ");
    Serial.println(trigMillis);
  }

  while (Serial.available()) {
    uint8_t b = Serial.read();

    if (have == 0) {
      if (b == CMD_DAC) need = 6;
      else if (b == CMD_RST) need = 3;
      else if (b == CMD_TRIG) need = 4;
      else if (b == CMD_CH9_RST) need = 3;
      else if (b == CMD_SPI) need = 0; // length comes from the count byte
      else continue; // not a command byte, drop it to resynchronize
    }
    msg[have++] = b;

    if (have == 2 && msg[0] == CMD_SPI) {
      if (b == 0 || b > SPI_MAX_BYTES) { // bad count, drop the message
        have = 0;
        continue;
      }
      need = 2 + b;
    }

    if (need != 0 && have == need) {
      if (msg[0] == CMD_DAC) handleDacCommand(msg);
      else if (msg[0] == CMD_RST) pulseReset(((uint16_t)msg[1] << 8) | msg[2]);
      else if (msg[0] == CMD_CH9_RST) pulseCh9Reset(((uint16_t)msg[1] << 8) | msg[2]);
      else if (msg[0] == CMD_TRIG) setTrigPin(msg[1], ((uint16_t)msg[2] << 8) | msg[3]);
      else handleSpiCommand(msg);
      have = 0;
      need = 0;
    }
  }
}
