// rotor - VE7TXK antenna rotor controller
//
// Uno driving a Yaesu G-450ADC through its control box. relays on D6 (CW)
// and D7 (CCW), HIGH = run. pot wiper on A0, fault LED on D8.
//
// the station server talks to this over USB at 115200. GS-232 style
// commands still work from any terminal so it can be driven by hand.
//
//   C            heading, GS-232 style (+0185)
//   C2           heading + elevation (+0185+0000)
//   Mhhh         turn to compass heading hhh
//   Gnnn         turn to nnn degrees of travel from the CCW stop (0..range)
//   R / L        run CW / CCW until S or the soft limit
//   S or A       stop
//   ?            status as one JSON line
//   ?S           settings and calibration points as one JSON line
//   CAL          auto calibration, see below
//   Hhhh         antenna is really pointing at hhh right now, learn it
//   Paaaa,nnn    add a point by hand: ADC aaaa = nnn degrees of travel
//   PDn          delete point n
//   PC           clear all points
//   X key val    change a setting (see setKey)
//   DEF          factory defaults (wipes points too)
//
// heading = (start + travel) mod 360. travel comes from calibration points,
// piecewise linear, so a pot that isn't straight still reads right.
//
// auto calibration:
//   the motor turns at a steady speed, so time is a better ruler than the
//   pot. it runs a full sweep CW and a full sweep CCW, logs the pot every
//   half second, and turns time into degrees. averaging both directions
//   cancels the start/stop lag. then a coast test in each direction sets the
//   motor offset and the stop lead for each way.
//
// readings: each one is cfg.avg samples with the top and bottom thrown out,
// then a rolling average over the last cfg.filt readings (16 x 20 ms by
// default). that kills the ADC noise without much lag.
//
// after every turn it also checks where it really ended up and nudges the
// stop lead for that direction, so it keeps getting closer on its own.

#include <EEPROM.h>
#include <avr/wdt.h>

#define PIN_CW   6
#define PIN_CCW  7
#define PIN_POT  A0
#define PIN_LED  8
#define BAUD     115200
#define FW_VER   "1.1"

#define MAGIC      0x7A45
#define SET_VER    3
#define MAX_POINTS 16
#define AUTO_PTS   11          // sweep points, every 45 deg on a 450 rotor

struct Point {
  int16_t adc;
  int16_t raw;          // degrees of travel from the CCW stop
  uint8_t user;         // 1 = learned from a real heading, wins over sweep points
};

struct Settings {
  uint16_t magic;
  uint8_t  ver;
  int16_t  range;       // degrees of travel stop to stop
  int16_t  start;       // compass heading at the CCW stop
  int16_t  leadCw;      // stop this far early turning CW (tenths of a degree)
  int16_t  leadCcw;     // same, turning CCW
  int16_t  runoff;      // ADC counts the pot reads high while the motor runs
  uint16_t stallMs;     // no movement for this long while running = stall
  uint16_t maxRunS;     // longest single run
  uint16_t dirDelayMs;  // rest before reversing
  int16_t  margin;      // soft limit inside each stop, degrees
  int16_t  db10;        // don't bother moving if closer than this (tenths)
  uint8_t  overlap;     // 0 = shortest way, 1 = stay out of the overlap
  uint8_t  avg;         // ADC samples per reading
  uint8_t  tune;        // 1 = adjust the stop leads after every turn
  uint8_t  filt;        // rolling average length, readings (20 ms each)
  uint8_t  npts;
  Point    pts[MAX_POINTS];
};

Settings cfg;

void setDefaults() {
  memset(&cfg, 0, sizeof(cfg));
  cfg.magic = MAGIC;
  cfg.ver = SET_VER;
  cfg.range = 450;
  cfg.start = 0;
  cfg.leadCw = 10;
  cfg.leadCcw = 10;
  cfg.runoff = 9;
  cfg.stallMs = 3000;
  cfg.maxRunS = 120;
  cfg.dirDelayMs = 1500;
  cfg.margin = 1;
  cfg.db10 = 10;
  cfg.overlap = 0;
  cfg.avg = 16;
  cfg.tune = 1;
  cfg.filt = 16;
  cfg.npts = 0;
}

void saveCfg() { EEPROM.put(0, cfg); }

void loadCfg() {
  EEPROM.get(0, cfg);
  if (cfg.magic != MAGIC || cfg.ver != SET_VER || cfg.npts > MAX_POINTS ||
      cfg.range < 90 || cfg.range > 540 || cfg.avg == 0 || cfg.avg > 64 ||
      cfg.filt == 0 || cfg.filt > 32) {
    setDefaults();
    saveCfg();
  }
}

// ---------------------------------------------------------------- reading

float adcF = 0;          // filtered ADC
bool motorOn = false;
int8_t motorDir = 0;     // 1 = CW, -1 = CCW

// one reading: n samples with the highest and lowest thrown out, so a single
// spike from the relays or the long pot cable can't drag it
float readAdcAvg(uint8_t n) {
  long s = 0;
  int lo = 1023, hi = 0;
  for (uint8_t i = 0; i < n; i++) {
    int v = analogRead(PIN_POT);
    s += v;
    if (v < lo) lo = v;
    if (v > hi) hi = v;
  }
  if (n > 2) return (float)(s - lo - hi) / (n - 2);
  return (float)s / n;
}

// rolling average of the last cfg.filt readings
#define RING_MAX 32
float ring[RING_MAX];
uint8_t ringPos = 0;

void ringFill(float v) {
  for (uint8_t i = 0; i < RING_MAX; i++) ring[i] = v;
  ringPos = 0;
}

float ringPush(float v) {
  uint8_t n = cfg.filt;
  ring[ringPos] = v;
  ringPos = (ringPos + 1) % n;
  float s = 0;                  // re-add every time, no float drift
  for (uint8_t i = 0; i < n; i++) s += ring[i];
  return s / n;
}

void sortPoints() {
  for (uint8_t a = 1; a < cfg.npts; a++) {
    Point t = cfg.pts[a];
    int8_t b = a - 1;
    while (b >= 0 && cfg.pts[b].adc > t.adc) { cfg.pts[b + 1] = cfg.pts[b]; b--; }
    cfg.pts[b + 1] = t;
  }
}

bool calibrated() { return cfg.npts >= 2; }

// ADC to degrees of travel. past the end points keep the end slope.
float adcToRaw(float adc) {
  if (!calibrated()) return adc * cfg.range / 1023.0;
  uint8_t i = 1;
  while (i < cfg.npts - 1 && adc > cfg.pts[i].adc) i++;
  float a0 = cfg.pts[i - 1].adc, a1 = cfg.pts[i].adc;
  float r0 = cfg.pts[i - 1].raw, r1 = cfg.pts[i].raw;
  if (a1 == a0) return r0;
  return r0 + (adc - a0) * (r1 - r0) / (a1 - a0);
}

// the reading jumps while the motor pulls current, take it back off
float adcTrue() { return motorOn ? adcF - cfg.runoff : adcF; }
float rawNow() { return adcToRaw(adcTrue()); }

float wrap360(float h) {
  while (h < 0) h += 360;
  while (h >= 360) h -= 360;
  return h;
}

float headingNow() { return wrap360(cfg.start + rawNow()); }

// ---------------------------------------------------------------- motor

enum State : uint8_t { ST_IDLE, ST_RUN, ST_WAIT };
enum Mode : uint8_t { MD_NONE, MD_GOTO, MD_JOG, MD_CAL };

State state = ST_IDLE;
Mode mode = MD_NONE;
int8_t wantDir = 0;
float target = -1;          // degrees of travel
unsigned long tMotor = 0, tStop = 0, tProg = 0, tWait = 0;
float progAdc = 0;
int8_t lastDir = 0;
char msg[40] = "";
bool fault = false;

// after a turn, check where it really settled and tune that direction's lead
bool checkPending = false;
unsigned long tCheck = 0;
float checkTarget = 0;
int8_t checkDir = 0;
float lastErr = 0;

void setMsg(const __FlashStringHelper *m) {
  strncpy_P(msg, (const char *)m, sizeof(msg) - 1);
  msg[sizeof(msg) - 1] = 0;
}

void event(const __FlashStringHelper *m) {
  Serial.print(F("{\"t\":\"e\",\"m\":\""));
  Serial.print(m);
  Serial.println(F("\"}"));
}

void motorOff() {
  digitalWrite(PIN_CW, LOW);
  digitalWrite(PIN_CCW, LOW);
  if (motorOn) {
    tStop = millis();
    lastDir = motorDir;
  }
  motorOn = false;
  motorDir = 0;
}

void motorRun(int8_t dir) {
  digitalWrite(PIN_CW, LOW);
  digitalWrite(PIN_CCW, LOW);
  delayMicroseconds(200);
  digitalWrite(dir > 0 ? PIN_CW : PIN_CCW, HIGH);
  motorOn = true;
  motorDir = dir;
  tMotor = tProg = millis();
  progAdc = adcF;
}

// start moving, waiting out the reversal delay if we just went the other way
void beginMove(int8_t dir) {
  fault = false;
  checkPending = false;
  digitalWrite(PIN_LED, LOW);
  if (motorOn && motorDir == dir) return;
  if (motorOn) motorOff();
  wantDir = dir;
  bool reversing = lastDir != 0 && lastDir != dir;
  if (reversing && millis() - tStop < cfg.dirDelayMs) {
    state = ST_WAIT;
    tWait = tStop + cfg.dirDelayMs;
  } else {
    motorRun(dir);
    state = ST_RUN;
  }
}

void stopAll() {
  motorOff();
  state = ST_IDLE;
  mode = MD_NONE;
  target = -1;
}

void faultStop(const __FlashStringHelper *m) {
  stopAll();
  fault = true;
  digitalWrite(PIN_LED, HIGH);
  setMsg(m);
  event(m);
}

// pick which travel position gets us to a compass heading
float travelFor(float hdg) {
  float lo = cfg.margin, hi = cfg.range - cfg.margin;
  float t1 = wrap360(hdg - cfg.start);
  float t2 = t1 + 360;
  float now = rawNow();
  bool ok1 = t1 >= lo && t1 <= hi;
  bool ok2 = t2 >= lo && t2 <= hi;
  if (ok1 && ok2) {
    if (cfg.overlap == 1) return t1;
    return fabs(t1 - now) <= fabs(t2 - now) ? t1 : t2;
  }
  if (ok1) return t1;
  if (ok2) return t2;
  return constrain(t1, lo, hi);   // inside the margin, go as close as allowed
}

void gotoTravel(float t) {
  if (!calibrated()) { setMsg(F("not calibrated")); event(F("not calibrated")); return; }
  t = constrain(t, (float)cfg.margin, (float)(cfg.range - cfg.margin));
  float now = rawNow();
  if (fabs(t - now) * 10 < cfg.db10) { setMsg(F("already there")); return; }
  mode = MD_GOTO;
  target = t;
  setMsg(F("turning"));
  beginMove(t > now ? 1 : -1);
}

void jog(int8_t dir) {
  mode = MD_JOG;
  target = -1;
  setMsg(dir > 0 ? F("running CW") : F("running CCW"));
  beginMove(dir);
}

// ---------------------------------------------------------------- auto cal

// phases:
//  1 run CCW to the stop          2 settle, read the CCW end
//  3 sweep CW to the stop, log    4 settle, read the CW end
//  5 sweep CCW to the stop, log   6 settle, read the CCW end again
//  7 coast test turning CW        8 settle, measure
//  9 coast test turning CCW      10 settle, measure, build points, save
#define SWEEP_MS   600
#define SWEEP_MAX  200            // 120 s of logging per sweep
uint16_t sweep[2][SWEEP_MAX];     // ADC x4, [0] = CW sweep, [1] = CCW sweep
uint8_t sweepN[2];
int16_t sweepFirst[2], sweepLast[2];
unsigned long tSweep = 0;
uint8_t calPh = 0;
unsigned long calT = 0;
float calCcw = 0, calCw = 0;
float calBefore = 0, calAfter = 0;
float calB[2], calO[2], calR[2], calTgt[2];
int16_t calSaveOff = 0, calSaveCw = 0, calSaveCcw = 0;
Point userPts[5];                 // learned points, held aside during cal
uint8_t userN = 0;

void calStart() {
  stopAll();
  checkPending = false;
  calSaveOff = cfg.runoff;
  calSaveCw = cfg.leadCw;
  calSaveCcw = cfg.leadCcw;
  userN = 0;
  for (uint8_t i = 0; i < cfg.npts && userN < 5; i++)
    if (cfg.pts[i].user) userPts[userN++] = cfg.pts[i];
  mode = MD_CAL;
  calPh = 1;
  setMsg(F("cal: finding CCW stop"));
  event(F("cal started"));
  beginMove(-1);
}

void calAbort() {
  cfg.runoff = calSaveOff;
  cfg.leadCw = calSaveCw;
  cfg.leadCcw = calSaveCcw;
  calPh = 0;
  stopAll();
  setMsg(F("cal aborted"));
  event(F("cal aborted"));
}

void sweepBegin(uint8_t k) {
  sweepN[k] = 0;
  sweepFirst[k] = -1;
  sweepLast[k] = 0;
  tSweep = 0;
}

// called every loop while a sweep runs
void sweepLog(uint8_t k) {
  unsigned long now = millis();
  if (tSweep && now - tSweep < SWEEP_MS) return;
  tSweep = now;
  if (sweepN[k] >= SWEEP_MAX) return;
  uint8_t i = sweepN[k]++;
  sweep[k][i] = (uint16_t)lroundf(adcF * 4);
  // timing starts when the relay closes. the start lag is the same both ways
  // so it cancels when the two sweeps are averaged. the end is the last
  // sample that still moved.
  if (i == 0) sweepFirst[k] = 0;
  else if (abs((int16_t)sweep[k][i] - (int16_t)sweep[k][i - 1]) > 2) sweepLast[k] = i;
}

// ADC x4 at a fraction of the sweep's moving time, interpolated
float sweepAt(uint8_t k, float f) {
  float a = sweepFirst[k] + f * (sweepLast[k] - sweepFirst[k]);
  int16_t i = (int16_t)a;
  if (i < 0) i = 0;
  if (i >= sweepN[k] - 1) return sweep[k][sweepN[k] - 1];
  float fr = a - i;
  return sweep[k][i] + fr * ((float)sweep[k][i + 1] - sweep[k][i]);
}

// rebuild the points: sweep points every 45 deg plus any learned ones
void buildPoints() {
  // the provisional line used for the coast tests already replaced the
  // points, so the learned ones come from the copy taken at the start
  Point *keep = userPts;
  uint8_t nk = userN;

  bool sweepsOk = sweepFirst[0] >= 0 && sweepFirst[1] >= 0 &&
                  sweepLast[0] - sweepFirst[0] > 20 && sweepLast[1] - sweepFirst[1] > 20;
  cfg.npts = 0;
  for (uint8_t j = 0; j < AUTO_PTS; j++) {
    float f = (float)j / (AUTO_PTS - 1);
    float adc;
    if (j == 0) adc = calCcw;
    else if (j == AUTO_PTS - 1) adc = calCw;
    else if (!sweepsOk) adc = calCcw + f * (calCw - calCcw);
    else {
      // CW sweep at f, CCW sweep at 1-f, both read high by the motor offset
      float a = (sweepAt(0, f) + sweepAt(1, 1.0 - f)) / 8.0;
      adc = a - cfg.runoff;
    }
    int16_t ai = (int16_t)lroundf(adc);
    bool nearUser = false;
    for (uint8_t u = 0; u < nk; u++)
      if (abs(keep[u].adc - ai) < 12) nearUser = true;
    if (nearUser && j != 0 && j != AUTO_PTS - 1) continue;
    cfg.pts[cfg.npts++] = {ai, (int16_t)lroundf(f * cfg.range), 0};
  }
  for (uint8_t u = 0; u < nk && cfg.npts < MAX_POINTS; u++)
    if (keep[u].adc > calCcw + 3 && keep[u].adc < calCw - 3) cfg.pts[cfg.npts++] = keep[u];
  sortPoints();
}

// the motor stops the test turns itself, this grabs the readings right
// around the relay dropping out
void calStopSample() {
  calBefore = readAdcAvg(8);
  motorOff();
  state = ST_IDLE;
  delay(60);
  calAfter = readAdcAvg(8);
}

void calService() {
  unsigned long now = millis();
  if (calPh != 2 && calPh != 4 && calPh != 6 && calPh != 8 && calPh != 10) return;
  if (now - calT < 1500) return;
  float rest = readAdcAvg(64);

  switch (calPh) {
    case 2:
      calCcw = rest;
      calPh = 3;
      sweepBegin(0);
      setMsg(F("cal: sweeping CW"));
      beginMove(1);
      break;
    case 4:
      calCw = rest;
      if (calCw - calCcw < 100) { calAbort(); faultStop(F("cal: stops too close")); return; }
      calPh = 5;
      sweepBegin(1);
      setMsg(F("cal: sweeping CCW"));
      beginMove(-1);
      break;
    case 6:
      calCcw = (calCcw + rest) / 2;
      // provisional straight line so the test turns know where to stop
      cfg.npts = 2;
      cfg.pts[0] = {(int16_t)lroundf(calCcw), 0, 0};
      cfg.pts[1] = {(int16_t)lroundf(calCw), cfg.range, 0};
      cfg.runoff = 0;
      cfg.leadCw = 0;
      cfg.leadCcw = 0;
      calPh = 7;
      target = cfg.range * 0.55;
      calTgt[0] = target;
      setMsg(F("cal: coast test CW"));
      beginMove(1);
      break;
    case 8:
    case 10: {
      uint8_t k = calPh == 8 ? 0 : 1;
      calB[k] = calBefore;
      calO[k] = calBefore - calAfter;   // reading drop when the relay opened
      calR[k] = rest;
      if (calPh == 8) {
        calPh = 9;
        target = adcToRaw(rest) - 60;
        calTgt[1] = target;
        setMsg(F("cal: coast test CCW"));
        beginMove(-1);
        break;
      }
      // the drop also has 60 ms of coasting in it. CW makes it look smaller,
      // CCW bigger, so the average is the real offset.
      float o = (calO[0] + calO[1]) / 2.0;
      // coast = where it really was when the relay opened vs where it ended
      float cCw = adcToRaw(calR[0]) - adcToRaw(calB[0] - o);
      float cCcw = adcToRaw(calB[1] - o) - adcToRaw(calR[1]);
      cfg.runoff = (int16_t)lroundf(o);
      cfg.leadCw = constrain((int16_t)lroundf(cCw * 10), -50, 150);
      cfg.leadCcw = constrain((int16_t)lroundf(cCcw * 10), -50, 150);
      buildPoints();
      saveCfg();
      calPh = 0;
      mode = MD_NONE;
      target = -1;
      setMsg(F("cal done"));
      event(F("cal done"));
      break;
    }
  }
}

// ---------------------------------------------------------------- self tuning

void tuneService() {
  if (!checkPending || state != ST_IDLE || mode == MD_CAL) return;
  if (millis() - tCheck < 1500) return;
  checkPending = false;
  float err = rawNow() - checkTarget;
  lastErr = err;
  float over = checkDir > 0 ? err : -err;      // + = went past the target
  if (!cfg.tune || fabs(over) > 15) return;    // ignore anything silly
  if (fabs(over) < 0.3) return;
  int16_t step = (int16_t)lroundf(over * 5);    // half the error, in tenths
  int16_t &lead = checkDir > 0 ? cfg.leadCw : cfg.leadCcw;
  lead = constrain(lead + step, -50, 150);
  saveCfg();
}

// ---------------------------------------------------------------- motion loop

void motionService() {
  unsigned long now = millis();

  if (state == ST_WAIT && (long)(now - tWait) >= 0) {
    motorRun(wantDir);
    state = ST_RUN;
  }
  if (state != ST_RUN) {
    if (mode == MD_CAL) calService();
    return;
  }

  if (now - tMotor > (unsigned long)cfg.maxRunS * 1000UL) {
    if (mode == MD_CAL) calAbort();
    faultStop(F("run too long"));
    return;
  }

  if (fabs(adcF - progAdc) >= 3) {
    progAdc = adcF;
    tProg = now;
  }
  bool stalled = now - tMotor > 1500 && now - tProg > cfg.stallMs;

  if (mode == MD_CAL && (calPh == 1 || calPh == 3 || calPh == 5)) {
    if (calPh == 3) sweepLog(0);
    if (calPh == 5) sweepLog(1);
    if (stalled) {          // reached the stop, that's the point
      motorOff();
      state = ST_IDLE;
      calT = now;
      calPh++;
      setMsg(F("cal: settling"));
    }
    return;
  }

  if (stalled) {
    if (mode == MD_CAL) calAbort();
    faultStop(F("stalled"));
    return;
  }

  float raw = rawNow();

  if (calibrated() && mode != MD_CAL) {
    if ((motorDir > 0 && raw >= cfg.range - cfg.margin) ||
        (motorDir < 0 && raw <= cfg.margin)) {
      stopAll();
      setMsg(F("at soft limit"));
      return;
    }
  }

  if (target >= 0) {
    float remaining = motorDir > 0 ? target - raw : raw - target;
    int16_t lead = motorDir > 0 ? cfg.leadCw : cfg.leadCcw;
    if (remaining * 10 <= lead) {
      if (mode == MD_CAL) {
        calStopSample();
        calT = millis();
        calPh++;
        setMsg(F("cal: settling"));
      } else {
        checkTarget = target;
        checkDir = motorDir;
        stopAll();
        checkPending = true;
        tCheck = millis();
        setMsg(F("on target"));
      }
    }
  }
}

// ---------------------------------------------------------------- output

void printStatus() {
  const char *st = state == ST_RUN ? (motorDir > 0 ? "cw" : "ccw") : state == ST_WAIT ? "wait" : "idle";
  Serial.print(F("{\"t\":\"s\",\"az\":"));
  Serial.print(headingNow(), 1);
  Serial.print(F(",\"raw\":"));
  Serial.print(rawNow(), 1);
  Serial.print(F(",\"adc\":"));
  Serial.print(adcF, 1);
  Serial.print(F(",\"st\":\""));
  Serial.print(st);
  Serial.print(F("\",\"mode\":"));
  Serial.print(mode);
  Serial.print(F(",\"tgt\":"));
  Serial.print(target, 1);
  Serial.print(F(",\"cal\":"));
  Serial.print(calibrated() ? 1 : 0);
  Serial.print(F(",\"ph\":"));
  Serial.print(calPh);
  Serial.print(F(",\"fault\":"));
  Serial.print(fault ? 1 : 0);
  Serial.print(F(",\"err\":"));
  Serial.print(lastErr, 1);
  Serial.print(F(",\"msg\":\""));
  Serial.print(msg);
  Serial.print(F("\",\"up\":"));
  Serial.print(millis() / 1000);
  Serial.println(F("}"));
}

void printSettings() {
  Serial.print(F("{\"t\":\"c\",\"fw\":\"" FW_VER "\",\"range\":"));
  Serial.print(cfg.range);
  Serial.print(F(",\"start\":"));
  Serial.print(cfg.start);
  Serial.print(F(",\"leadcw\":"));
  Serial.print(cfg.leadCw / 10.0, 1);
  Serial.print(F(",\"leadccw\":"));
  Serial.print(cfg.leadCcw / 10.0, 1);
  Serial.print(F(",\"runoff\":"));
  Serial.print(cfg.runoff);
  Serial.print(F(",\"stall\":"));
  Serial.print(cfg.stallMs);
  Serial.print(F(",\"maxrun\":"));
  Serial.print(cfg.maxRunS);
  Serial.print(F(",\"dirdly\":"));
  Serial.print(cfg.dirDelayMs);
  Serial.print(F(",\"margin\":"));
  Serial.print(cfg.margin);
  Serial.print(F(",\"db\":"));
  Serial.print(cfg.db10 / 10.0, 1);
  Serial.print(F(",\"ovl\":"));
  Serial.print(cfg.overlap);
  Serial.print(F(",\"avg\":"));
  Serial.print(cfg.avg);
  Serial.print(F(",\"tune\":"));
  Serial.print(cfg.tune);
  Serial.print(F(",\"filt\":"));
  Serial.print(cfg.filt);
  Serial.print(F(",\"pts\":["));
  for (uint8_t i = 0; i < cfg.npts; i++) {
    if (i) Serial.print(',');
    Serial.print('[');
    Serial.print(cfg.pts[i].adc);
    Serial.print(',');
    Serial.print(cfg.pts[i].raw);
    Serial.print(',');
    Serial.print(cfg.pts[i].user);
    Serial.print(']');
  }
  Serial.println(F("]}"));
}

// ---------------------------------------------------------------- commands

char line[32];
uint8_t lineLen = 0;

bool allDigits(const char *s, uint8_t n) {
  for (uint8_t i = 0; i < n; i++) if (!isdigit(s[i])) return false;
  return true;
}

bool setKey(const char *k, long v) {
  if (!strcmp_P(k, PSTR("RANGE")) && v >= 90 && v <= 540) cfg.range = v;
  else if (!strcmp_P(k, PSTR("START")) && v >= 0 && v <= 359) cfg.start = v;
  else if (!strcmp_P(k, PSTR("LEADCW")) && v >= -50 && v <= 150) cfg.leadCw = v;
  else if (!strcmp_P(k, PSTR("LEADCCW")) && v >= -50 && v <= 150) cfg.leadCcw = v;
  else if (!strcmp_P(k, PSTR("RUNOFF")) && v >= -50 && v <= 50) cfg.runoff = v;
  else if (!strcmp_P(k, PSTR("STALL")) && v >= 1000 && v <= 20000) cfg.stallMs = v;
  else if (!strcmp_P(k, PSTR("MAXRUN")) && v >= 10 && v <= 600) cfg.maxRunS = v;
  else if (!strcmp_P(k, PSTR("DIRDLY")) && v >= 200 && v <= 10000) cfg.dirDelayMs = v;
  else if (!strcmp_P(k, PSTR("MARGIN")) && v >= 0 && v <= 30) cfg.margin = v;
  else if (!strcmp_P(k, PSTR("DB")) && v >= 0 && v <= 100) cfg.db10 = v;
  else if (!strcmp_P(k, PSTR("OVL")) && v >= 0 && v <= 1) cfg.overlap = v;
  else if (!strcmp_P(k, PSTR("AVG")) && v >= 1 && v <= 64) cfg.avg = v;
  else if (!strcmp_P(k, PSTR("TUNE")) && v >= 0 && v <= 1) cfg.tune = v;
  else if (!strcmp_P(k, PSTR("FILT")) && v >= 1 && v <= RING_MAX) { cfg.filt = v; ringFill(adcF); }
  else return false;
  saveCfg();
  return true;
}

void addPoint(int16_t adc, int16_t raw, uint8_t user) {
  for (uint8_t i = 0; i < cfg.npts; i++) {
    if (abs(cfg.pts[i].adc - adc) <= 6) {     // same spot, replace it
      cfg.pts[i] = {adc, raw, user};
      sortPoints();
      saveCfg();
      return;
    }
  }
  if (cfg.npts >= MAX_POINTS) { setMsg(F("points full")); return; }
  cfg.pts[cfg.npts++] = {adc, raw, user};
  sortPoints();
  saveCfg();
}

void handle(char *c) {
  uint8_t n = strlen(c);
  if (!n) return;
  bool idleNow = state == ST_IDLE;

  if (!strcmp_P(c, PSTR("?"))) { printStatus(); return; }
  if (!strcmp_P(c, PSTR("?S"))) { printSettings(); return; }
  if (!strcmp_P(c, PSTR("CAL"))) { calStart(); return; }
  if (!strcmp_P(c, PSTR("DEF"))) { stopAll(); setDefaults(); saveCfg(); printSettings(); return; }
  if (!strcmp_P(c, PSTR("PC"))) { cfg.npts = 0; saveCfg(); printSettings(); return; }

  if (!strcmp_P(c, PSTR("C"))) {
    char b[8];
    snprintf_P(b, sizeof(b), PSTR("+0%03d"), (int)lroundf(headingNow()) % 360);
    Serial.println(b);
    return;
  }
  if (!strcmp_P(c, PSTR("C2"))) {
    char b[14];
    snprintf_P(b, sizeof(b), PSTR("+0%03d+0000"), (int)lroundf(headingNow()) % 360);
    Serial.println(b);
    return;
  }
  if (!strcmp_P(c, PSTR("S")) || !strcmp_P(c, PSTR("A"))) {
    if (mode == MD_CAL) calAbort(); else { stopAll(); setMsg(F("stopped")); }
    checkPending = false;
    return;
  }
  if (mode == MD_CAL) { setMsg(F("cal running, S to abort")); return; }

  if (!strcmp_P(c, PSTR("R"))) { jog(1); return; }
  if (!strcmp_P(c, PSTR("L"))) { jog(-1); return; }

  if (c[0] == 'M' && n >= 2 && n <= 4 && allDigits(c + 1, n - 1)) {
    gotoTravel(travelFor(atoi(c + 1)));
    return;
  }
  if (c[0] == 'G' && n >= 2 && n <= 4 && allDigits(c + 1, n - 1)) {
    gotoTravel(atoi(c + 1));
    return;
  }
  if (c[0] == 'H' && n >= 2 && n <= 4 && allDigits(c + 1, n - 1)) {
    if (!idleNow) { setMsg(F("stop first")); return; }
    int h = atoi(c + 1) % 360;
    // which lap: the one closest to where we think we are
    float now = rawNow();
    float t1 = wrap360(h - cfg.start), t2 = t1 + 360;
    float t = (t2 <= cfg.range && fabs(t2 - now) < fabs(t1 - now)) ? t2 : t1;
    addPoint((int16_t)lroundf(readAdcAvg(64)), (int16_t)lroundf(t), 1);
    setMsg(F("point learned"));
    printSettings();
    return;
  }
  if (c[0] == 'P' && c[1] == 'D' && n >= 3 && allDigits(c + 2, n - 2)) {
    uint8_t i = atoi(c + 2);
    if (i < cfg.npts) {
      for (uint8_t j = i; j + 1 < cfg.npts; j++) cfg.pts[j] = cfg.pts[j + 1];
      cfg.npts--;
      saveCfg();
    }
    printSettings();
    return;
  }
  if (c[0] == 'P' && isdigit(c[1])) {
    char *comma = strchr(c, ',');
    if (comma) {
      *comma = 0;
      int a = atoi(c + 1), r = atoi(comma + 1);
      if (a >= 0 && a <= 1023 && r >= 0 && r <= cfg.range) addPoint(a, r, 1);
    }
    printSettings();
    return;
  }
  if (c[0] == 'X' && c[1] == ' ') {
    char *k = c + 2;
    char *sp = strchr(k, ' ');
    if (sp) {
      *sp = 0;
      if (!setKey(k, atol(sp + 1))) setMsg(F("bad setting"));
    }
    printSettings();
    return;
  }
  setMsg(F("unknown command"));
}

void serialService() {
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\r' || ch == '\n') {
      line[lineLen] = 0;
      handle(line);
      lineLen = 0;
    } else if (lineLen < sizeof(line) - 1) {
      line[lineLen++] = toupper(ch);
    }
  }
}

// ---------------------------------------------------------------- main

void setup() {
  digitalWrite(PIN_CW, LOW);
  digitalWrite(PIN_CCW, LOW);
  pinMode(PIN_CW, OUTPUT);
  pinMode(PIN_CCW, OUTPUT);
  pinMode(PIN_LED, OUTPUT);
  wdt_enable(WDTO_2S);
  Serial.begin(BAUD);
  loadCfg();
  adcF = readAdcAvg(64);
  ringFill(adcF);
  setMsg(F("ready"));
  event(F("boot"));
}

unsigned long tRead = 0;

void loop() {
  wdt_reset();
  unsigned long now = millis();
  if (now - tRead >= 20) {
    tRead = now;
    adcF = ringPush(readAdcAvg(cfg.avg));
  }
  serialService();
  motionService();
  tuneService();
}
