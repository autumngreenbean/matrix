/*
 * KB2040 PS/2 keyboard bring-up test (PlatformIO, Arduino-Pico core)
 *
 * Wiring (see the guide):
 *   keyboard V -> KB2040 RAW (USB 5V)
 *   keyboard G -> KB2040 GND
 *   keyboard C (clock) -> A0, plus 4.7k pull-up to 3V3
 *   keyboard D (data)  -> A1, plus 4.7k pull-up to 3V3
 *
 * The KB2040 talks to your computer over USB serial. Open the PlatformIO
 * Serial Monitor to see output and to send single-letter commands (press 'h').
 *
 * This is a bit-banged PS/2 HOST. The keyboard drives the clock; we sample
 * data on each falling clock edge. To send, we inhibit the clock, pull data
 * low, release the clock, and feed bits while the keyboard clocks them.
 * Both lines are open-collector: we only ever pull low or release (input),
 * never drive high, so the RP2040 pins never see more than the 3.3V pull-ups.
 */

#include <Arduino.h>
#include "hardware/gpio.h"

// ---- Pins ------------------------------------------------------------------
static const uint8_t PIN_CLK  = A0;  // keyboard "C"
static const uint8_t PIN_DATA = A1;  // keyboard "D"

// ---- Timing ----------------------------------------------------------------
static const uint32_t BIT_TIMEOUT_US  = 500;    // max wait for one clock edge
static const uint32_t INHIBIT_US      = 150;    // clock-low time to request-to-send
static const uint32_t DEVICE_START_US = 15000;  // keyboard must start clocking within this

// ---- Result codes ----------------------------------------------------------
static const int RX_TIMEOUT = -1;
static const int RX_ERROR   = -2;
static const int TX_FAIL    = -3;

// ---- State -----------------------------------------------------------------
static char     rawBits[12] = "";   // bits of the last frame, in arrival order
static uint32_t rxOk  = 0;
static uint32_t rxErr = 0;
static uint8_t  ledMask = 0;

// ---- Open-collector line helpers --------------------------------------------
// gpio_init() clears the output latch to 0, so "output" = pull low,
// "input" = release (the external pull-up raises the line).
static void lineInit(uint8_t p)           { gpio_init(p); gpio_disable_pulls(p); }
static inline void lineLow(uint8_t p)     { gpio_set_dir(p, GPIO_OUT); }
static inline void lineRelease(uint8_t p) { gpio_set_dir(p, GPIO_IN); }
static inline bool lineRead(uint8_t p)    { return gpio_get(p); }
static inline void setData(bool bit)      { if (bit) lineRelease(PIN_DATA); else lineLow(PIN_DATA); }

static bool waitLevel(uint8_t p, bool level, uint32_t timeoutUs) {
  uint32_t t0 = micros();
  while (lineRead(p) != level) {
    if ((uint32_t)(micros() - t0) > timeoutUs) return false;
  }
  return true;
}

// Wait until the clock has been high for 2 ms (bus idle) after an error.
static void resync() {
  uint32_t t0 = millis();
  uint32_t highSince = micros();
  while ((uint32_t)(millis() - t0) < 50) {
    if (!lineRead(PIN_CLK)) highSince = micros();
    else if ((uint32_t)(micros() - highSince) > 2000) return;
  }
}

// ---- Receive one byte from the keyboard -------------------------------------
// Returns 0..255, RX_TIMEOUT (nothing arrived), or RX_ERROR (bad frame).
// timeoutMs = 0 means "check once, don't wait".
static int readByte(uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (lineRead(PIN_CLK)) {
    if ((uint32_t)(millis() - t0) >= timeoutMs) return RX_TIMEOUT;
  }

  // Clock just fell: start bit. Frame = start(0), d0..d7, odd parity, stop(1).
  uint16_t frame = 0;
  int n = 0;
  bool ok = true;

  noInterrupts();  // ~1.1 ms; keeps USB interrupts from making us miss a bit
  for (; n < 11; n++) {
    if (n > 0) {
      if (!waitLevel(PIN_CLK, true, BIT_TIMEOUT_US) ||
          !waitLevel(PIN_CLK, false, BIT_TIMEOUT_US)) { ok = false; break; }
    }
    bool d = lineRead(PIN_DATA);
    rawBits[n] = d ? '1' : '0';
    if (d) frame |= (uint16_t)(1u << n);
  }
  rawBits[n] = 0;
  if (ok && !waitLevel(PIN_CLK, true, BIT_TIMEOUT_US)) ok = false;
  interrupts();

  if (!ok) { rxErr++; resync(); return RX_ERROR; }

  uint8_t data   = (frame >> 1) & 0xFF;
  bool    start  = frame & 1;
  bool    parity = (frame >> 9) & 1;
  bool    stop   = (frame >> 10) & 1;
  bool    parityOk = ((__builtin_popcount(data) + (parity ? 1 : 0)) & 1) == 1;

  if (start || !stop || !parityOk) { rxErr++; resync(); return RX_ERROR; }
  rxOk++;
  return data;
}

// ---- Send one byte to the keyboard ------------------------------------------
static bool writeByte(uint8_t b) {
  bool parity = (__builtin_popcount(b) & 1) == 0;  // odd parity
  bool ok = false;

  lineLow(PIN_CLK);                 // 1. inhibit: clock low >= 100 us
  delayMicroseconds(INHIBIT_US);
  lineLow(PIN_DATA);                // 2. data low = request to send
  delayMicroseconds(20);
  lineRelease(PIN_CLK);             // 3. release clock; keyboard takes over
  delayMicroseconds(5);

  do {
    if (!waitLevel(PIN_CLK, false, DEVICE_START_US)) break;  // 4. keyboard starts clocking

    noInterrupts();
    bool fail = false;
    for (int i = 0; i < 9; i++) {   // 8 data bits (LSB first) + parity
      bool bit = (i < 8) ? ((b >> i) & 1) : parity;
      setData(bit);
      if (!waitLevel(PIN_CLK, true, BIT_TIMEOUT_US) ||
          !waitLevel(PIN_CLK, false, BIT_TIMEOUT_US)) { fail = true; break; }
    }
    if (!fail) {
      lineRelease(PIN_DATA);        // stop bit = 1
      delayMicroseconds(10);        // let the line rise before looking for ACK
      fail = !(waitLevel(PIN_DATA, false, BIT_TIMEOUT_US) &&   // keyboard ACK: data low
               waitLevel(PIN_CLK,  false, BIT_TIMEOUT_US) &&
               waitLevel(PIN_CLK,  true,  BIT_TIMEOUT_US) &&
               waitLevel(PIN_DATA, true,  BIT_TIMEOUT_US));
    }
    interrupts();
    ok = !fail;
  } while (false);

  lineRelease(PIN_DATA);
  lineRelease(PIN_CLK);
  return ok;
}

// Send a command byte and return the keyboard's first response byte
// (normally 0xFA = ACK). Retries on 0xFE (resend).
static int sendCommand(uint8_t b) {
  for (int attempt = 0; attempt < 3; attempt++) {
    if (!writeByte(b)) return TX_FAIL;
    int r = readByte(100);
    if (r == 0xFE) continue;
    return r;
  }
  return 0xFE;
}

// ---- Printing helpers -------------------------------------------------------
static void printVal(int v) {
  if (v >= 0)               Serial.printf("0x%02X", v);
  else if (v == RX_TIMEOUT) Serial.print("no reply");
  else if (v == RX_ERROR)   Serial.printf("frame/parity error (bits=%s)", rawBits);
  else                      Serial.print("send failed (keyboard never clocked the byte)");
}

static void report(const char* label, int v, int expect) {
  Serial.printf("  %-16s ", label);
  printVal(v);
  if (expect >= 0) Serial.print(v == expect ? "   [OK]" : "   [unexpected]");
  Serial.println();
}

// ---- Commands ---------------------------------------------------------------
static void cmdHelp() {
  Serial.println();
  Serial.println("Commands (send a single letter):");
  Serial.println("  r  reset keyboard (0xFF)   expect FA then AA");
  Serial.println("  i  identify (0xF2)         MF2 keyboards: FA AB 83");
  Serial.println("  g  get scan code set       returns 1, 2 or 3");
  Serial.println("  1/2/3  set scan code set");
  Serial.println("  l  cycle LEDs (Scroll/Num/Caps)");
  Serial.println("  e  enable scanning (0xF4)   d  disable scanning (0xF5)");
  Serial.println("  p  echo test (0xEE)        expect EE");
  Serial.println("  s  status (line levels, frame counters)");
  Serial.println("  h  this help");
  Serial.println("Key presses print as raw hex. Set 2: F0 = key release, E0 = extended key.");
  Serial.println();
}

static void cmdStatus() {
  Serial.printf("\n[status] CLK=%d DATA=%d (both should idle at 1)  frames ok=%lu errors=%lu\n",
                lineRead(PIN_CLK), lineRead(PIN_DATA),
                (unsigned long)rxOk, (unsigned long)rxErr);
}

static void cmdReset() {
  Serial.println("\n[reset] sending 0xFF ...");
  int r = sendCommand(0xFF);
  report("ack", r, 0xFA);
  if (r == 0xFA) {
    int b = readByte(2000);  // self-test can take a while
    report("self-test", b, 0xAA);
    int extra = readByte(100);
    if (extra >= 0) report("extra byte", extra, -1);
  }
}

static void cmdIdentify() {
  Serial.println("\n[identify] sending 0xF2 ...");
  int r = sendCommand(0xF2);
  report("ack", r, 0xFA);
  if (r == 0xFA) {
    int n = 0, b;
    while ((b = readByte(100)) >= 0 && n < 4) { report("id byte", b, -1); n++; }
    if (n == 0) Serial.println("  (no ID bytes; some AT keyboards don't answer)");
  }
}

static void cmdGetScanSet() {
  Serial.println("\n[scan set] query ...");
  int r = sendCommand(0xF0);
  report("F0 ack", r, 0xFA);
  if (r != 0xFA) return;
  r = sendCommand(0x00);
  report("00 ack", r, 0xFA);
  if (r != 0xFA) return;
  report("current set", readByte(100), -1);
}

static void cmdSetScanSet(uint8_t set) {
  Serial.printf("\n[scan set] selecting set %u ...\n", set);
  int r = sendCommand(0xF0);
  report("F0 ack", r, 0xFA);
  if (r != 0xFA) return;
  r = sendCommand(set);
  report("set ack", r, 0xFA);
}

static void cmdLeds() {
  ledMask = (ledMask + 1) & 7;
  Serial.printf("\n[LEDs] mask=%u (bit0 Scroll, bit1 Num, bit2 Caps)\n", ledMask);
  int r = sendCommand(0xED);
  report("ED ack", r, 0xFA);
  if (r != 0xFA) return;
  r = sendCommand(ledMask);
  report("mask ack", r, 0xFA);
}

static void cmdSimple(const char* name, uint8_t code, int expect) {
  Serial.printf("\n[%s] sending 0x%02X ...\n", name, code);
  report("response", sendCommand(code), expect);
}

static void handleCmd(int c) {
  switch (c) {
    case 'r': cmdReset(); break;
    case 'i': cmdIdentify(); break;
    case 'g': cmdGetScanSet(); break;
    case '1': cmdSetScanSet(1); break;
    case '2': cmdSetScanSet(2); break;
    case '3': cmdSetScanSet(3); break;
    case 'l': cmdLeds(); break;
    case 'e': cmdSimple("enable", 0xF4, 0xFA); break;
    case 'd': cmdSimple("disable", 0xF5, 0xFA); break;
    case 'p': cmdSimple("echo", 0xEE, 0xEE); break;
    case 's': cmdStatus(); break;
    case 'h': case '?': cmdHelp(); break;
    default: break;  // ignore Enter and anything else
  }
}

// ---- Arduino entry points -----------------------------------------------------
void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && (uint32_t)(millis() - t0) < 8000) {}  // wait for the monitor
  delay(300);

  lineInit(PIN_CLK);
  lineInit(PIN_DATA);
  delay(50);

  Serial.println();
  Serial.println("=== KB2040 PS/2 keyboard test ===");
  Serial.println("Clock on A0, Data on A1.");
  Serial.printf("Idle levels: CLK=%d DATA=%d (expect both 1)\n",
                lineRead(PIN_CLK), lineRead(PIN_DATA));
  if (!lineRead(PIN_CLK) || !lineRead(PIN_DATA)) {
    Serial.println("WARNING: a line idles low. Check the 4.7k pull-ups to 3V3, the");
    Serial.println("         wiring, and that the keyboard is powered from RAW.");
  }

  Serial.println("\nListening 1.5 s for a power-on self-test byte (usually 0xAA)...");
  report("power-on byte", readByte(1500), 0xAA);

  cmdReset();
  cmdHelp();
  Serial.println("Now press keys on the keyboard.\n");
}

void loop() {
  while (Serial.available()) handleCmd(Serial.read());

  static uint32_t lastRx = 0;
  static bool lineOpen = false;

  int b = readByte(0);
  if (b >= 0) {
    Serial.printf(" %02X", b);
    lineOpen = true;
    lastRx = millis();
  } else if (b == RX_ERROR) {
    if (lineOpen) { Serial.println(); lineOpen = false; }
    Serial.printf("RX frame error, bits=%s (ok=%lu errors=%lu)\n",
                  rawBits, (unsigned long)rxOk, (unsigned long)rxErr);
  } else if (lineOpen && (uint32_t)(millis() - lastRx) > 40) {
    Serial.println();
    lineOpen = false;
  }
}