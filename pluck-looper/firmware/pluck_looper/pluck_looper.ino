// Pluck Looper: 8 pads + record button + 2 knobs + tilt -> raw MIDI over USB serial (115200)
// for the "Pluck Looper" Max for Live device. No audio on the board.
//
// Pads 23 22 21 19 18 5 17 16, record 32 (to GND)
// Knob 1: 33/14, Knob 2: 34/35. OLED + MMA8451 on I2C SDA 4, SCL 15
//
// 90 pad 7F      pad hit (hand or loop)
// B0 01/02 40+d  knob turned d clicks
// B0 14/15/16 v  tilt X/Y/Z, -1..+1 g -> 0..127
//
// Record: press = rec, press again = loop, hold 1 s = clear

#include <Wire.h>
#include <esp_log.h>
#include <U8g2lib.h>
#include <Adafruit_MMA8451.h>

const long     BAUD        = 115200;
const uint8_t  CC_KNOB1    = 1;
const uint8_t  CC_KNOB2    = 2;
const uint8_t  CC_TILT_X   = 20;
const uint8_t  CC_TILT_Y   = 21;
const uint8_t  CC_TILT_Z   = 22;
const float    ACC_SMOOTH  = 0.3f;
const uint32_t TILT_EVERY_MS   = 20;
const uint32_t TILT_RESEND_MS  = 500;

const int   SR      = 44100;
const float DECAY_S = 0.45;
const int   SCREEN_NOTES[8] = {48, 51, 53, 55, 58, 60, 63, 65};

const int BTN_PINS[8] = {23, 22, 21, 19, 18, 5, 17, 16};
const int REC_PIN     = 32;

const unsigned long IDLE_MS = 5000;
volatile unsigned long lastInput = 0;

const float TILT_DEAD = 5.0f;
const float TILT_FULL = 60.0f;
const bool  SWAP_AXES = false;
Adafruit_MMA8451 mma;
bool mmaOk = false;
volatile float accX = 0, accY = 0, accZ = 1;
volatile float triAmt = 0, sawAmt = 0;

const int OLED_SDA = 4;
const int OLED_SCL = 15;
U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);

const int ENC_STEPS_PER_CLICK = 4;
const int8_t QDEC[16] = {0,-1,1,0, 1,0,0,-1, -1,0,0,1, 0,1,-1,0};
struct Encoder {
  int pinA, pinB;
  uint8_t prev;
  volatile long raw;
  long lastPos;
};
Encoder encCut   = {33, 14, 0, 0, 0};
Encoder encPitch = {34, 35, 0, 0, 0};
volatile unsigned long knobAt[2] = {0, 0};
volatile int knobDir[2] = {0, 0};

const int TABLE = 1024;
float sineTab[TABLE];
volatile unsigned long trigAt[8] = {0};

enum State { IDLE, RECORDING, LOOPING };
volatile State state = IDLE;

struct Event { uint32_t t; uint8_t note; };
const int MAX_EVENTS = 2048;
Event events[MAX_EVENTS];
volatile int  nEvents = 0;
volatile uint32_t loopLen = 0;
volatile uint32_t recPos  = 0;
volatile uint32_t playPos = 0;
uint32_t recStartUs = 0, loopStartUs = 0;
int  playIdx = 0;
const uint32_t MIN_LOOP_US = 100000;

bool lastState[8];
unsigned long lastPress[8];
bool recLast = HIGH;
unsigned long recDownAt = 0, recLastPress = 0;
bool recHoldHandled = false;

void send3(uint8_t a, uint8_t b, uint8_t c) {
  uint8_t m[3] = {a, b, c};
  Serial.write(m, 3);
}

void noteOn(int b) {
  send3(0x90, b, 127);
  trigAt[b] = millis();
}

void sendKnob(uint8_t cc, long d) {
  long v = constrain(64 + d, 1, 127);
  send3(0xB0, cc, (uint8_t)v);
}

uint8_t accCC(float g) {
  long v = 64 + lroundf(g * 63.5f);
  return (uint8_t)constrain(v, 0, 127);
}

void serviceTilt() {
  if (!mmaOk) return;
  static uint32_t lastAt = 0, lastFull = 0;
  static int last[3] = {-1, -1, -1};
  const uint8_t ccs[3] = {CC_TILT_X, CC_TILT_Y, CC_TILT_Z};
  uint32_t now = millis();
  if (now - lastAt < TILT_EVERY_MS) return;
  lastAt = now;
  int v[3] = {accCC(accX), accCC(accY), accCC(accZ)};
  bool resend = now - lastFull >= TILT_RESEND_MS;
  for (int i = 0; i < 3; i++) {
    bool moved = abs(v[i] - last[i]) >= 2 || ((v[i] == 0 || v[i] == 127 || v[i] == 64) && v[i] != last[i]);
    if (moved || resend) { send3(0xB0, ccs[i], v[i]); last[i] = v[i]; }
  }
  if (resend) lastFull = now;
}

void initEncoder(Encoder &e) {
  pinMode(e.pinA, INPUT_PULLUP);
  pinMode(e.pinB, INPUT_PULLUP);
  e.prev = (digitalRead(e.pinA) << 1) | digitalRead(e.pinB);
}

void pollEncoder(Encoder &e) {
  uint8_t ab = (digitalRead(e.pinA) << 1) | digitalRead(e.pinB);
  if (ab != e.prev) {
    e.raw += QDEC[(e.prev << 2) | ab];
    e.prev = ab;
  }
}

long encoderDelta(Encoder &e) {
  long pos = e.raw / ENC_STEPS_PER_CLICK;
  long d = pos - e.lastPos;
  e.lastPos = pos;
  return d;
}

void readEncoders() {
  long d = encoderDelta(encCut);
  if (d != 0) {
    lastInput = millis(); knobAt[0] = lastInput; knobDir[0] = d > 0 ? 1 : -1;
    sendKnob(CC_KNOB1, d);
  }
  d = encoderDelta(encPitch);
  if (d != 0) {
    lastInput = millis(); knobAt[1] = lastInput; knobDir[1] = d > 0 ? 1 : -1;
    sendKnob(CC_KNOB2, d);
  }
}

const unsigned long PREROLL_MS = 150;

void startRecording() {
  nEvents = 0; recPos = 0; recStartUs = micros(); state = RECORDING;
  unsigned long now = millis();
  for (int b = 0; b < 8; b++) {
    if (lastPress[b] != 0 && now - lastPress[b] < PREROLL_MS && nEvents < MAX_EVENTS) {
      events[nEvents].t = 0;
      events[nEvents].note = b;
      nEvents = nEvents + 1;
    }
  }
}

void stopRecordingAndLoop() {
  uint32_t len = micros() - recStartUs;
  if (len < MIN_LOOP_US) { state = IDLE; return; }
  loopLen = len; loopStartUs = micros(); playPos = 0; playIdx = 0; state = LOOPING;
}

void clearLoop() {
  state = IDLE; nEvents = 0; loopLen = 0;
}

void recordNote(int b) {
  if (state == RECORDING && nEvents < MAX_EVENTS) {
    events[nEvents].t = micros() - recStartUs;
    events[nEvents].note = b;
    nEvents = nEvents + 1;
  }
}

void runLooper() {
  if (state == RECORDING) recPos = micros() - recStartUs;
  if (state != LOOPING || loopLen == 0) return;
  uint32_t el = micros() - loopStartUs;
  for (;;) {
    uint32_t lim = el < loopLen ? el : loopLen;
    while (playIdx < nEvents && events[playIdx].t <= lim) {
      noteOn(events[playIdx].note);
      playIdx++;
    }
    if (el < loopLen) break;
    loopStartUs += loopLen;   // keeps the loop from drifting
    el -= loopLen;
    playIdx = 0;
  }
  playPos = el;
}

void readButtons() {
  unsigned long now = millis();

  bool r = digitalRead(REC_PIN);
  if (recLast == HIGH && r == LOW && now - recLastPress > 150) {
    recDownAt = now; recLastPress = now; recHoldHandled = false; lastInput = now;
    if (state == RECORDING) stopRecordingAndLoop();
    else                    startRecording();
  }
  if (r == LOW && !recHoldHandled && now - recDownAt > 1000) {
    clearLoop(); recHoldHandled = true;
  }
  recLast = r;

  for (int b = 0; b < 8; b++) {
    bool s = digitalRead(BTN_PINS[b]);
    if (lastState[b] == HIGH && s == LOW && now - lastPress[b] > 80) {
      lastPress[b] = now; lastInput = now;
      noteOn(b);
      recordNote(b);
    }
    lastState[b] = s;
  }
}

float tiltAmount(float deg) {
  deg = fabsf(deg);
  if (deg <= TILT_DEAD) return 0;
  float t = constrain((deg - TILT_DEAD) / (TILT_FULL - TILT_DEAD), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

void readTilt() {
  if (!mmaOk) return;
  static float rollS = 0, pitchS = 0;
  mma.read();
  float x = mma.x, y = mma.y, z = mma.z;
  float ax = x / 4096.0f, ay = y / 4096.0f;
  if (SWAP_AXES) { float t = ax; ax = ay; ay = t; }
  accX += ACC_SMOOTH * (ax - accX);
  accY += ACC_SMOOTH * (ay - accY);
  accZ += ACC_SMOOTH * (z / 4096.0f - accZ);
  float g = sqrtf(x * x + y * y + z * z) / 4096.0f;
  if (g < 0.85f || g > 1.15f) return;
  rollS  += 0.2f * (atan2f(x, z) * 57.3f - rollS);
  pitchS += 0.2f * (atan2f(y, z) * 57.3f - pitchS);
  float roll = rollS, pitch = pitchS;
  if (SWAP_AXES) { float t = roll; roll = pitch; pitch = t; }
  float tri = tiltAmount(roll), saw = tiltAmount(pitch);
  if (tri + saw > 1.0f) { float k = 1.0f / (tri + saw); tri *= k; saw *= k; }
  triAmt = tri;
  sawAmt = saw;
}

float padEnv(int b) {
  unsigned long t0 = trigAt[b];
  if (t0 == 0) return 0;
  float s = (millis() - t0) / 1000.0f;
  if (s > 5 * DECAY_S) return 0;
  return expf(-s / DECAY_S);
}

// screensaver: XY scope of a fake copy of the plucks (x = signal, y = same signal a bit later)
const int CAP_N   = 2048;
const int XY_DELAY = 57;
const int XY_PTS  = 600;

float virtualSample(int i, const float* hz, const float* age, float tri, float saw) {
  float ago = (float)(CAP_N - i) / SR;
  float sinA = 1.0f - tri - saw, mix = 0;
  for (int b = 0; b < 8; b++) {
    if (age[b] < 0) continue;
    float since = age[b] - ago;
    if (since < 0) continue;
    float ph = hz[b] * since; ph -= floorf(ph);
    float w = sinA * sineTab[(int)(ph * TABLE) & (TABLE - 1)];
    if (tri > 0.001f) { float t = ph + 0.25f; if (t >= 1) t -= 1; w += tri * 1.1f * (1.0f - 4.0f * fabsf(t - 0.5f)); }
    if (saw > 0.001f) { float t = ph + 0.5f;  if (t >= 1) t -= 1; w += saw * 0.28f * (2.0f * t - 1.0f); }
    mix += 0.10f * expf(-since / DECAY_S) * w;
  }
  return tanhf(mix);
}

void drawScope() {
  static float pk = 0;
  static float xs[XY_PTS], ys[XY_PTS];
  float hz[8], age[8];
  unsigned long now = millis();
  for (int b = 0; b < 8; b++) {
    hz[b] = 440.0f * powf(2.0f, (SCREEN_NOTES[b] - 69) / 12.0f);
    unsigned long t0 = trigAt[b];
    age[b] = (t0 != 0 && now - t0 < 5 * DECAY_S * 1000) ? (now - t0) / 1000.0f : -1.0f;
  }
  float tri = triAmt, saw = sawAmt;
  float peak = 0;
  for (int j = 0; j < XY_PTS; j++) {
    int i = XY_DELAY + (int)((float)j / XY_PTS * (CAP_N - XY_DELAY - 1));
    xs[j] = virtualSample(i, hz, age, tri, saw);
    ys[j] = virtualSample(i - XY_DELAY, hz, age, tri, saw);
    if (fabsf(xs[j]) > peak) peak = fabsf(xs[j]);
  }
  pk += (peak > pk ? 0.5f : 0.05f) * (peak - pk);
  float quiet = 1.0f - constrain(pk / 0.05f, 0.0f, 1.0f);
  float g  = (1.0f - quiet) / max(pk, 0.02f);
  float hw = 0.25f + 0.75f * quiet;
  float t  = millis() * 0.001f;
  float ca = cosf(t * 0.25f), sa = sinf(t * 0.25f);

  oled.clearBuffer();
  int px = -1, py = -1;
  for (int j = 0; j < XY_PTS; j++) {
    float k = (float)j / XY_PTS;
    float x = xs[j] * g, y = ys[j] * g;
    float e  = expf(-k * 1.2f);
    float hx = (sinf(2 * PI * 6.00f * k + t * 0.90f) + 0.6f * sinf(2 * PI * 9.02f * k + t * 0.37f)) * e / 1.6f;
    float hy = (sinf(2 * PI * 4.01f * k + t * 0.60f + 1) + 0.6f * sinf(2 * PI * 6.97f * k + t * 0.23f)) * e / 1.6f;
    x = (1.0f - hw * 0.5f) * x + hw * hx;
    y = (1.0f - hw * 0.5f) * y + hw * hy;
    int sx = 64 + (int)((x * ca - y * sa) * 46.0f);
    int sy = 32 + (int)((x * sa + y * ca) * 29.0f);
    if (px >= 0) oled.drawLine(px, py, sx, sy);
    px = sx; py = sy;
  }
  oled.sendBuffer();
}

void drawScreen() {
  char txt[32];
  State st = state;

  oled.clearBuffer();

  oled.setFont(u8g2_font_6x10_tf);
  if (st == IDLE) {
    oled.drawBox(1, 2, 7, 7);
    oled.drawStr(12, 10, "IDLE");
  } else if (st == RECORDING) {
    if ((millis() / 400) % 2) oled.drawDisc(4, 5, 3);
    else                      oled.drawCircle(4, 5, 3);
    snprintf(txt, sizeof(txt), "REC %.1fs", recPos / 1e6f);
    oled.drawStr(12, 10, txt);
  } else {
    oled.drawTriangle(1, 1, 1, 9, 8, 5);
    snprintf(txt, sizeof(txt), "LOOP %.1fs %d", loopLen / 1e6f, (int)nEvents);
    oled.drawStr(12, 10, txt);
  }

  oled.drawFrame(0, 14, 128, 9);
  if (st == LOOPING && loopLen > 0) {
    int w = (int)((uint64_t)playPos * 124 / loopLen);
    oled.drawBox(2, 16, w, 5);
    int n = nEvents;
    for (int i = 0; i < n; i++) {
      int x = 2 + (int)((uint64_t)events[i].t * 124 / loopLen);
      oled.drawVLine(x, 24, 2);
    }
  } else if (st == RECORDING) {
    int w = (recPos / 100000) % 124;
    oled.drawBox(2, 16, w, 5);
  }

  oled.setFont(u8g2_font_5x7_tf);
  unsigned long now = millis();
  for (int k = 0; k < 2; k++) {
    bool lit = knobAt[k] != 0 && now - knobAt[k] < 250;
    snprintf(txt, sizeof(txt), "K%d%s", k + 1, lit ? (knobDir[k] > 0 ? ">" : "<") : " ");
    oled.drawStr(k * 24, 34, txt);
  }
  if (mmaOk) snprintf(txt, sizeof(txt), "%d %d %d", accCC(accX), accCC(accY), accCC(accZ));
  else       snprintf(txt, sizeof(txt), "NO TILT");
  oled.drawStr(128 - oled.getStrWidth(txt), 34, txt);

  for (int i = 0; i < 8; i++) {
    int x = i * 16 + 1;
    int h = (int)(padEnv(i) * 18.0f);
    if (h > 18) h = 18;
    oled.drawFrame(x, 36, 14, 20);
    if (h > 0) oled.drawBox(x + 1, 55 - h, 12, h);
  }

  oled.setFont(u8g2_font_4x6_tf);
  for (int i = 0; i < 8; i++) {
    snprintf(txt, sizeof(txt), "%d", i + 1);
    int x = i * 16 + 1 + (14 - oled.getStrWidth(txt)) / 2;
    oled.drawStr(x, 63, txt);
  }

  oled.sendBuffer();
}

void displayTask(void *arg) {
  Wire.begin(OLED_SDA, OLED_SCL);
  oled.begin();
  oled.setBusClock(400000);
  mmaOk = mma.begin(0x1D) || mma.begin(0x1C);
  if (mmaOk) mma.setRange(MMA8451_RANGE_2_G);
  for (;;) {
    readTilt();
    if (millis() - lastInput > IDLE_MS) drawScope();
    else                                drawScreen();
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void setup() {
  Serial.begin(BAUD);
  Serial.setDebugOutput(false);
  esp_log_level_set("*", ESP_LOG_NONE);   // system logs would end up in the MIDI stream
  for (int i = 0; i < TABLE; i++) sineTab[i] = sinf(2 * PI * i / TABLE);

  for (int b = 0; b < 8; b++) {
    pinMode(BTN_PINS[b], INPUT_PULLUP);
    lastState[b] = HIGH; lastPress[b] = 0;
  }
  pinMode(REC_PIN, INPUT_PULLUP);

  initEncoder(encCut);
  initEncoder(encPitch);

  xTaskCreatePinnedToCore(displayTask, "oled", 4096, NULL, 1, NULL, 0);
}

void loop() {
  pollEncoder(encCut);
  pollEncoder(encPitch);

  static uint32_t lastUi = 0;
  uint32_t now = millis();
  if (now - lastUi >= 5) {
    lastUi = now;
    readButtons();
    readEncoders();
  }

  runLooper();
  serviceTilt();
}
