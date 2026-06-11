/*
 * CamStandV1 - TMC2209 fire-test firmware (Raspberry Pi Pico / RP2040)
 * --------------------------------------------------------------------
 * First power-on of the rebuilt circuit. Goals, in order:
 *   1) Prove the UART link works   -> read registers back over hardware Serial1.
 *   2) Calibrate the driver        -> internal ref, external Rsense, conservative
 *                                     current, stealthChop, reduced standstill.
 *   3) Fire the stepper            -> spin on command (Serial) so nothing moves
 *                                     or heats until we've confirmed (1) and (2).
 *
 * Why "disabled until commanded": the whole reason we're here is a motor that
 * cooked itself last build. So boot lands in a SAFE state (driver de-energized,
 * not stepping) and prints a calibration report. You energize + spin by typing
 * commands. Type 'h' for the menu.
 *
 * Wiring (Twotrees TMC2209 -> Pico), VIO=3.3V, GND shared, VREF/INDEX unused:
 *   EN=GP3(LOW=on)  MS1=GP2  MS2=GP6  DIAG=GP4  DIR=GP27  STEP=GP26   (GP7 unused)
 *   PDN_UART is one chip pin broken out to two pads ("PDN" + "USART", same node):
 *     GP0 (UART0 TX) -> 1k series -> PDN/USART node ;  GP1 (UART0 RX) -> node direct.
 *
 * AS5600 magnetic encoder (closed-loop position-of-record), I2C0:
 *   SDA=GP8  SCL=GP9  VCC=3.3V  GND=GND  DIR=GND (fix count direction)
 *   Diametric magnet centered on the shaft end, ~0.5-3mm from the chip face.
 *   Single-turn absolute (12-bit, 4096/rev); multiturn tracked in software here.
 */

#include <Arduino.h>
#include <TMCStepper.h>
#include <Wire.h>

// ---- Pin map (new Pico circuit) ----
constexpr uint8_t PIN_EN     = 3;   // EN     active LOW
constexpr uint8_t PIN_MS1    = 2;   // MS1    UART address bit0
constexpr uint8_t PIN_MS2    = 6;   // MS2    UART address bit1
// GP7 INTENTIONALLY UNUSED - Twotrees board has no SPREAD pin; GP7 was mistakenly
// tied to PDN_UART and held LOW, which shorted the UART line. Do not reuse for PDN.
constexpr uint8_t PIN_DIAG   = 4;   // DIAG   driver status / stallGuard out
constexpr uint8_t PIN_DIR    = 27;   // DIR
constexpr uint8_t PIN_STEP   = 26;   // STEP
// UART0: TX=GP0 (default), RX=GP1 (default) -> Serial1

// ---- AS5600 encoder (I2C0 on GP8/GP9) ----
constexpr uint8_t PIN_SDA = 8;
constexpr uint8_t PIN_SCL = 9;
constexpr uint8_t AS5600_ADDR      = 0x36;
constexpr uint8_t AS5600_RAW_ANGLE = 0x0C;  // 12-bit, unfiltered (0x0C hi, 0x0D lo)
constexpr uint8_t AS5600_STATUS    = 0x0B;  // MD=bit5 ML=bit4 MH=bit3
constexpr uint8_t AS5600_AGC       = 0x1A;  // gain: mid-range = good magnet gap
constexpr int32_t ENC_CPR          = 4096;  // counts per revolution

// ---- TMC config ----
constexpr uint8_t  TMC_ADDR = 0b00;     // MS1/MS2 both LOW
constexpr float    R_SENSE  = 0.11f;    // typical TMC2209 module sense resistor
constexpr uint32_t TMC_BAUD = 19200;    // slow + forgiving for single-wire half-duplex

// ---- Motion / current (the conservative starting point) ----
// NEMA17 is unlabeled; assume ~1.5A/phase max, run gentle for a light cam-pan load.
constexpr uint16_t STEPS_PER_REV   = 3200;  // 200 full steps * 1/16 microstep
constexpr uint16_t DEFAULT_CURR_MA = 600;   // RMS run current
constexpr float    HOLD_MULT       = 0.30f; // standstill = 30% of run current
constexpr float    DEFAULT_RPM     = 30.0f;

TMC2209Stepper driver(&Serial1, R_SENSE, TMC_ADDR);

// ---- Runtime state ----
uint16_t runCurrent = DEFAULT_CURR_MA;
float    targetRpm  = DEFAULT_RPM;
bool     energized  = false;   // EN low?
bool     running    = false;   // continuous spin?
bool     dirForward = true;
bool     spread     = false;   // false = stealthChop
bool     thermalLog = false;
long     stepsLeft  = 0;       // for indexed (degree) moves

uint32_t stepIntervalUs = 0;   // derived from targetRpm
uint32_t lastStepUs     = 0;
uint32_t lastReportMs   = 0;

// ---- Position state ----
long     stepPos     = 0;      // signed COMMANDED microstep position (multiturn)
long     encTurns    = 0;      // software multiturn accumulator for the encoder
uint16_t encLastRaw  = 0;      // last raw count, for wrap detection
int32_t  encZero     = 0;      // counts captured at "home" (z command)
long     stepZero    = 0;      // commanded microsteps captured at "home"
bool     encPresent  = false;  // magnet detected at boot?
bool     encLog      = false;  // stream position?
uint32_t lastEncUs   = 0;      // throttle for encoder sampling
uint32_t lastEncLogMs= 0;

void recomputeInterval() {
  stepIntervalUs = (uint32_t)(60000000.0f / (targetRpm * STEPS_PER_REV));
}

// ---- AS5600 helpers ----
uint16_t as5600Read12(uint8_t reg) {
  Wire.beginTransmission(AS5600_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return 0xFFFF;   // NACK / not present
  if (Wire.requestFrom(AS5600_ADDR, (uint8_t)2) != 2) return 0xFFFF;
  uint16_t hi = Wire.read(), lo = Wire.read();
  return ((hi << 8) | lo) & 0x0FFF;
}
uint8_t as5600Read8(uint8_t reg) {
  Wire.beginTransmission(AS5600_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return 0xFF;
  if (Wire.requestFrom(AS5600_ADDR, (uint8_t)1) != 1) return 0xFF;
  return Wire.read();
}

// Sample the encoder and fold single-turn wraps into encTurns. Throttled so it
// never blocks the step ISR-substitute in loop(); at our speeds 2ms sampling is
// far faster than half a turn, so wrap detection can't miss a revolution.
void updateEncoder() {
  if (micros() - lastEncUs < 2000) return;
  lastEncUs = micros();
  uint16_t raw = as5600Read12(AS5600_RAW_ANGLE);
  if (raw == 0xFFFF) return;                  // skip a bad read, don't corrupt turns
  int diff = (int)raw - (int)encLastRaw;
  if (diff < -ENC_CPR / 2) encTurns++;        // wrapped 4095->0 going forward
  else if (diff > ENC_CPR / 2) encTurns--;    // wrapped 0->4095 going backward
  encLastRaw = raw;
}

int32_t  encoderCounts()  { return encTurns * ENC_CPR + encLastRaw; }
float    encoderDegrees() { return (encoderCounts() - encZero) * (360.0f / ENC_CPR); }
float    commandedDegrees(){ return (stepPos - stepZero) * (360.0f / STEPS_PER_REV); }

void applyCurrent() {
  driver.rms_current(runCurrent, HOLD_MULT);
}

// Settle the single-wire link before trusting it: the first transaction or two
// after begin() can drop on this bus, which silently loses config writes.
bool waitForLink(uint8_t tries) {
  for (uint8_t i = 0; i < tries; i++) {
    if (driver.test_connection() == 0) return true;
    delay(20);
  }
  return false;
}

// On this bus the first read after a write burst can drop (returns 0 -> decodes
// to a default like 256 microsteps). So trust a readback only when two reads in a
// row agree; that rejects a transient drop without faking a config failure.
template<typename T, typename Fn>
T stableRead(Fn fn) {
  T prev = fn();
  for (uint8_t i = 0; i < 6; i++) {
    T cur = fn();
    if (cur == prev) return cur;
    prev = cur;
  }
  return prev;
}

// Apply all config, then READ BACK and re-apply until it actually sticks. On this
// half-duplex link a dropped WRITE would otherwise leave e.g. microsteps on the
// MS-pin default (8) or current at a chip default (~1A) - dangerous for the motor.
void calibrateDriver() {
  driver.begin();
  for (uint8_t attempt = 0; attempt < 4; attempt++) {
    driver.I_scale_analog(false);   // ignore VREF pin (it's floating) -> internal ref
    driver.internal_Rsense(false);  // use the module's external sense resistor
    driver.pdn_disable(true);       // PDN pin is UART -> let UART own standstill
    driver.mstep_reg_select(true);  // microsteps from UART, not MS pins (MS=address)
    driver.toff(5);                 // enable chopper
    driver.microsteps(16);          // -> 3200 steps/rev
    driver.pwm_autoscale(true);     // stealthChop current autoscaling
    driver.en_spreadCycle(spread);  // false = stealthChop (cooler/quieter at low rpm)
    driver.iholddelay(8);           // smooth ramp to hold current after motion stops
    applyCurrent();
    // verify the two that bit us: 16 microsteps and current near request
    uint16_t ms = stableRead<uint16_t>([]{ return driver.microsteps(); });
    uint16_t mA = stableRead<uint16_t>([]{ return driver.rms_current(); });
    if (ms == 16 && mA > runCurrent - 80 && mA < runCurrent + 80) {
      Serial.print(F("calibration OK on attempt ")); Serial.println(attempt + 1);
      return;
    }
    Serial.print(F("calibration retry (ms=")); Serial.print(ms);
    Serial.print(F(" mA=")); Serial.print(mA); Serial.println(F(")"));
    delay(20);
  }
  Serial.println(F("!! calibration did NOT verify - check current/microsteps before spinning"));
}

// GP0(TX) and GP1(RX) both sit on the PDN_UART node, so a byte the Pico sends
// echoes back into its own RX *without the TMC replying*. This isolates faults:
//   PASS -> Pico UART + GP0/GP1/PDN wiring are continuous => suspect chip power
//           (VIO 3.3V? GND shared?) or a dead/cold-jointed chip.
//   FAIL -> the loop GP0->1k->PDN->GP1 is broken: cold joint, wrong/oversized
//           resistor, or the GP1 "incase" wire not actually landed on PDN.
bool uartLoopback() {
  while (Serial1.available()) Serial1.read();   // flush
  Serial1.write(0xAB);
  Serial1.flush();                              // block until TX completes
  uint32_t t0 = millis();
  while (!Serial1.available() && millis() - t0 < 50) { /* wait for echo */ }
  if (!Serial1.available()) return false;
  return Serial1.read() == 0xAB;
}

void printStatus() {
  uint16_t res = driver.test_connection();   // 0 = OK
  uint32_t drv = driver.DRV_STATUS();
  Serial.println(F("---- TMC2209 status ----"));
  Serial.print(F("  UART test_connection (0=OK): ")); Serial.println(res);
  Serial.print(F("  IFCNT (write counter):       ")); Serial.println(driver.IFCNT());
  Serial.print(F("  version (should be 0x21):    0x")); Serial.println(driver.version(), HEX);
  Serial.print(F("  rms_current set (mA):        ")); Serial.println(driver.rms_current());
  Serial.print(F("  cs_actual (current scale):   ")); Serial.println(driver.cs_actual());
  Serial.print(F("  microsteps:                  ")); Serial.println(driver.microsteps());
  Serial.print(F("  stealthChop (1=on):          ")); Serial.println(!spread);
  Serial.print(F("  otpw / ot (overtemp):        "));
  Serial.print(driver.otpw()); Serial.print(F(" / ")); Serial.println(driver.ot());
  Serial.print(F("  DIAG pin:                    ")); Serial.println(digitalRead(PIN_DIAG));
  Serial.print(F("  DRV_STATUS:                  0x")); Serial.println(drv, HEX);
  Serial.print(F("  energized=")); Serial.print(energized);
  Serial.print(F(" running="));    Serial.print(running);
  Serial.print(F(" dir="));        Serial.print(dirForward ? F("FWD") : F("REV"));
  Serial.print(F(" rpm="));        Serial.println(targetRpm);
  Serial.println(F("------------------------"));
}

void printHelp() {
  Serial.println(F("\nCommands:"));
  Serial.println(F("  e / d      energize / de-energize (EN)"));
  Serial.println(F("  r / s      run continuous / stop   (s = instant, no Enter)"));
  Serial.println(F("  f / b      direction forward / backward"));
  Serial.println(F("  g <deg>    move relative degrees (e.g. g 90)"));
  Serial.println(F("  v <rpm>    set speed       (e.g. v 45)"));
  Serial.println(F("  c <mA>     set run current (e.g. c 600)"));
  Serial.println(F("  0 / 1      stealthChop / spreadCycle"));
  Serial.println(F("  t          toggle 1s thermal/status log"));
  Serial.println(F("  a          read encoder + magnet health now"));
  Serial.println(F("  n          toggle encoder/position stream"));
  Serial.println(F("  z          set HOME here (zero commanded + encoder)"));
  Serial.println(F("  i          print status now"));
  Serial.println(F("  h / ?      this help\n"));
}

void setEnergized(bool on) {
  energized = on;
  digitalWrite(PIN_EN, on ? LOW : HIGH);
  if (!on) { running = false; stepsLeft = 0; }
  Serial.println(on ? F(">> ENERGIZED") : F(">> de-energized (idle)"));
}

void handleLine(char *line) {
  // first non-space char is the command; rest may hold a number
  char *p = line;
  while (*p == ' ' || *p == '\t') p++;
  char cmd = *p;
  float arg = atof(p + 1);

  switch (cmd) {
    case 'e': setEnergized(true);  break;
    case 'd': setEnergized(false); break;
    case 'r':
      if (!energized) setEnergized(true);
      running = true; stepsLeft = 0;
      Serial.println(F(">> running"));
      break;
    case 's':
      running = false; stepsLeft = 0;
      Serial.println(F(">> stopped"));
      break;
    case 'f': dirForward = true;  digitalWrite(PIN_DIR, LOW);  Serial.println(F(">> dir FWD")); break;
    case 'b': dirForward = false; digitalWrite(PIN_DIR, HIGH); Serial.println(F(">> dir REV")); break;
    case 'g': {
      long steps = (long)(fabs(arg) * STEPS_PER_REV / 360.0f);
      if (arg < 0) { dirForward = false; digitalWrite(PIN_DIR, HIGH); }
      else         { dirForward = true;  digitalWrite(PIN_DIR, LOW);  }
      if (!energized) setEnergized(true);
      stepsLeft = steps; running = false;
      Serial.print(F(">> move ")); Serial.print(arg); Serial.print(F(" deg = "));
      Serial.print(steps); Serial.println(F(" steps"));
      break;
    }
    case 'v':
      if (arg > 0) { targetRpm = arg; recomputeInterval(); }
      Serial.print(F(">> rpm = ")); Serial.println(targetRpm);
      break;
    case 'c':
      if (arg > 0) { runCurrent = (uint16_t)arg; applyCurrent(); }
      Serial.print(F(">> run current (mA) = ")); Serial.println(runCurrent);
      break;
    case '0': spread = false; driver.en_spreadCycle(false); Serial.println(F(">> stealthChop")); break;
    case '1': spread = true;  driver.en_spreadCycle(true);  Serial.println(F(">> spreadCycle")); break;
    case 't': thermalLog = !thermalLog; Serial.print(F(">> thermal log ")); Serial.println(thermalLog ? F("ON") : F("OFF")); break;
    case 'a': {                          // read encoder + magnet health now
      uint16_t raw = as5600Read12(AS5600_RAW_ANGLE);
      uint8_t  st  = as5600Read8(AS5600_STATUS);
      uint8_t  agc = as5600Read8(AS5600_AGC);
      if (raw == 0xFFFF || st == 0xFF) { Serial.println(F(">> encoder: NO RESPONSE (check SDA/SCL/3V3/GND)")); break; }
      Serial.print(F(">> enc raw=")); Serial.print(raw);
      Serial.print(F(" ang=")); Serial.print(raw * (360.0f / ENC_CPR), 2);
      Serial.print(F("  total_deg=")); Serial.print(encoderDegrees(), 2);
      Serial.print(F("  commanded_deg=")); Serial.print(commandedDegrees(), 2);
      Serial.print(F("  err=")); Serial.print(encoderDegrees() - commandedDegrees(), 2);
      Serial.print(F("  | MD=")); Serial.print((st >> 5) & 1);   // magnet detected
      Serial.print(F(" ML=")); Serial.print((st >> 4) & 1);      // too weak / far
      Serial.print(F(" MH=")); Serial.print((st >> 3) & 1);      // too strong / close
      Serial.print(F(" AGC=")); Serial.println(agc);
      break;
    }
    case 'n': encLog = !encLog; Serial.print(F(">> encoder log ")); Serial.println(encLog ? F("ON") : F("OFF")); break;
    case 'z':                            // set HOME: zero both commanded and measured here
      stepZero = stepPos; encZero = encoderCounts();
      Serial.println(F(">> HOME set (commanded & encoder zeroed here)"));
      break;
    case 'i': printStatus(); break;
    case 'h': case '?': printHelp(); break;
    case '\0': break;  // empty line
    default:
      Serial.print(F("?? unknown: ")); Serial.println(cmd);
      break;
  }
}

void pollSerial() {
  static char buf[32];
  static uint8_t n = 0;
  while (Serial.available()) {
    char ch = Serial.read();
    // PANIC KEYS: act on the raw character, no Enter required. A stop must never
    // wait for a line terminator or a buffered argument.
    if (ch == 's' || ch == 0x1B /*ESC*/) {       // stop stepping (stays energized/holding)
      running = false; stepsLeft = 0; n = 0;
      Serial.println(F(">> STOP"));
      continue;
    }
    if (ch == 'd') {                              // de-energize -> motor goes limp
      setEnergized(false); n = 0;
      continue;
    }
    if (ch == '\n' || ch == '\r') {
      buf[n] = '\0';
      if (n > 0) handleLine(buf);
      n = 0;
    } else if (n < sizeof(buf) - 1) {
      buf[n++] = ch;
    }
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(PIN_EN, OUTPUT);
  digitalWrite(PIN_EN, HIGH);          // de-energized first
  pinMode(PIN_STEP, OUTPUT); digitalWrite(PIN_STEP, LOW);
  pinMode(PIN_DIR, OUTPUT);  digitalWrite(PIN_DIR, LOW);
  pinMode(PIN_MS1, OUTPUT);  digitalWrite(PIN_MS1, LOW);   // address straps -> 0
  pinMode(PIN_MS2, OUTPUT);  digitalWrite(PIN_MS2, LOW);
  pinMode(PIN_DIAG, INPUT);
  // NOTE: GP7 deliberately UNUSED. Twotrees board has no SPREAD pin - GP7 was
  // wrongly wired to PDN_UART and held LOW, clamping the UART line to ground.
  // That was the bug. stealthChop/spreadCycle is now controlled over UART only.

  recomputeInterval();

  // Hardware UART0 on GP0(TX)/GP1(RX) - these are the default pins, set anyway.
  Serial1.setTX(0);
  Serial1.setRX(1);
  Serial1.begin(TMC_BAUD);

  // give the host serial monitor a moment to attach before the report
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 2000) { /* wait up to 2s */ }

  Serial.println(F("\n=== CamStandV1 fire test (Pico + TMC2209) ==="));

  // Step 0: is the wire even continuous? (chip-independent)
  Serial.print(F("UART loopback (GP0->PDN->GP1): "));
  if (uartLoopback())
    Serial.println(F("PASS - Pico UART + wiring OK. If chip still silent -> VIO/GND/chip."));
  else
    Serial.println(F("FAIL - GP0/1k/PDN/GP1 loop is broken (cold joint / resistor / GP1 wire)."));

  // Settle the link first (first transactions can drop), THEN configure.
  if (waitForLink(10))
    Serial.println(F("UART link OK - chip is answering."));
  else
    Serial.println(F("!! UART link FAILED - check GP0/1 wiring, 1k resistor, GND, VIO, VMOT."));

  calibrateDriver();

  // ---- AS5600 encoder on I2C0 (GP8/GP9) ----
  Wire.setSDA(PIN_SDA);
  Wire.setSCL(PIN_SCL);
  Wire.begin();
  Wire.setClock(400000);
  delay(5);
  uint8_t est = as5600Read8(AS5600_STATUS);
  encPresent = (est != 0xFF) && ((est >> 5) & 1);   // MD bit
  encLastRaw = as5600Read12(AS5600_RAW_ANGLE);
  if (encLastRaw == 0xFFFF) encLastRaw = 0;
  Serial.print(F("AS5600 encoder: "));
  if (est == 0xFF)        Serial.println(F("NO RESPONSE - check SDA=GP8 SCL=GP9, 3V3, GND."));
  else if (!encPresent)   Serial.println(F("present but NO MAGNET detected (MD=0) - check magnet gap/centering."));
  else                    Serial.println(F("OK - magnet detected. Use 'a' to read, 'n' to stream, 'z' to home."));

  printStatus();
  printHelp();
  Serial.println(F("Safe state: motor DISABLED & stopped. Type 'e' then 'r' to spin."));
}

void loop() {
  pollSerial();
  updateEncoder();   // throttled inside; keeps multiturn accumulator current

  // Non-blocking step generation so Serial stays responsive while spinning.
  if (energized && (running || stepsLeft > 0)) {
    uint32_t now = micros();
    if (now - lastStepUs >= stepIntervalUs) {
      lastStepUs = now;
      digitalWrite(PIN_STEP, HIGH);
      delayMicroseconds(3);
      digitalWrite(PIN_STEP, LOW);
      stepPos += dirForward ? 1 : -1;          // track commanded position
      if (stepsLeft > 0 && --stepsLeft == 0)
        Serial.println(F(">> move complete"));
    }
  }

  if (thermalLog && millis() - lastReportMs >= 1000) {
    lastReportMs = millis();
    // ONE UART read, decode fields locally. cs_actual/otpw/ot/DRV_STATUS are all
    // the same register - reading it 4x quadrupled the loop stall (and the lag
    // before a keypress was seen) for no extra info.
    uint32_t st = driver.DRV_STATUS();
    Serial.print(F("t=")); Serial.print(millis() / 1000);
    Serial.print(F("s cs=")); Serial.print((st >> 16) & 0x1F);  // CS_ACTUAL[20:16]
    Serial.print(F(" otpw=")); Serial.print(st & 0x1);          // bit 0
    Serial.print(F(" ot=")); Serial.print((st >> 1) & 0x1);     // bit 1
    Serial.print(F(" DRV_STATUS=0x")); Serial.println(st, HEX);
  }

  if (encLog && millis() - lastEncLogMs >= 200) {
    lastEncLogMs = millis();
    float cmd = commandedDegrees(), enc = encoderDegrees();
    Serial.print(F("pos cmd=")); Serial.print(cmd, 2);
    Serial.print(F("deg enc=")); Serial.print(enc, 2);
    Serial.print(F("deg err=")); Serial.print(enc - cmd, 2);
    Serial.print(F("deg raw=")); Serial.println(encLastRaw);
  }
}
