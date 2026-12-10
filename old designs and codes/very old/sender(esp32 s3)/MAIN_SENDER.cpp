/*
  Heart rate bracelet - sender side
  Board: ESP32-S3, MAX30102 pulse sensor, SSD1306 OLED

  What it does:
   - reads the pulse from the MAX30102 and shows the BPM on the OLED
   - tries to join the WiFi called "uu"
   - looks for the receiver bracelet and sends it the BPM over ESP-NOW
   - if the BPM is under 55 or over 120 the red LED lights up and the buzzer beeps

  Wiring:
   SDA = GPIO8, SCL = GPIO9 (OLED and MAX30102 share these two wires, both on 3V3)
   Passive buzzer = GPIO1
   Red LED = GPIO2 (with a 220 ohm resistor to GND)
   Power button = GPIO4 to GND (press once = off, press again = on)

  Libraries: Adafruit GFX, Adafruit SSD1306
  Board in Arduino IDE: ESP32S3 Dev Module
*/

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_sleep.h>
#include <driver/rtc_io.h>
#include <driver/gpio.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// pins
#define PIN_SDA     8
#define PIN_SCL     9
#define PIN_BUZZER  1
#define PIN_LED_R   2
#define PIN_BTN     4

// alert settings
#define BPM_LOW        55      // under this = alert
#define BPM_HIGH       120     // over this = alert
#define ALERT_ON_MS    2000    // must stay out of range for 2 s before we alert (no false alarms)
#define ALERT_HYST     2       // must come back 2 BPM inside the range before the alert stops
#define BUZZER_FREQ    2500    // passive buzzer tone in Hz

#define DEBOUNCE_MS    40      // button must be held this long to count as a press

// wifi
const char* WIFI_SSID = "uu";
const char* WIFI_PASS = "12345678";

// the message we send to the receiver
#define MAGIC 0xB7
enum : uint8_t { PKT_REQ = 1, PKT_DATA = 2, PKT_ACK = 3 };

typedef struct __attribute__((packed)) {
  uint8_t magic;
  uint8_t type;
  uint8_t bpm;
  uint8_t valid;     // 1 = finger is on the sensor and the BPM is real
  uint8_t seq;
} Packet;

const uint8_t BROADCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

Adafruit_SSD1306 display(128, 64, &Wire, -1);

// wifi state
bool wifiOk = false;
bool wifiConnecting = false;
uint32_t wifiStart = 0;
uint32_t wifiLastTry = 0;

// esp-now state
uint8_t receiverMac[6] = {0};
bool paired = false;
uint8_t seqNo = 0;
volatile bool gotAck = false;
volatile uint32_t lastAck = 0;
uint8_t ackMac[6];
uint8_t channel = 1;

uint32_t lastBeacon = 0;
uint32_t lastHop = 0;
uint32_t lastSend = 0;
uint32_t lastDraw = 0;


// =====================================================
//  MAX30102 sensor (I2C address 0x57)
// =====================================================
#define MAX_ADDR         0x57
#define IR_LED_CURRENT   0x3C   // 12 mA. Go up to 0xFF if the signal is weak
#define RED_LED_CURRENT  0x02   // red light isn't needed for pulse, keep it almost off

bool maxOk = false;
uint8_t maxFails = 0;

bool maxWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(MAX_ADDR);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}

bool maxRead(uint8_t reg, uint8_t* buf, uint8_t len) {
  Wire.beginTransmission(MAX_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint16_t)MAX_ADDR, (size_t)len, true) != len) return false;
  for (uint8_t i = 0; i < len; i++) {
    buf[i] = Wire.read();
  }
  return true;
}

// throw away whatever is in the sensor's buffer
void maxFlush() {
  maxWrite(0x04, 0);
  maxWrite(0x05, 0);
  maxWrite(0x06, 0);
}

bool maxBegin() {
  // check it's really a MAX30102
  uint8_t id = 0;
  if (!maxRead(0xFF, &id, 1) || id != 0x15) return false;

  // reset it and wait for the reset to finish
  maxWrite(0x09, 0x40);
  for (int i = 0; i < 20; i++) {
    delay(10);
    uint8_t mode = 0x40;
    if (maxRead(0x09, &mode, 1) && !(mode & 0x40)) break;
  }

  maxWrite(0x02, 0x00);          // no interrupts, we just read the buffer ourselves
  maxWrite(0x03, 0x00);
  maxFlush();
  maxWrite(0x08, 0x50);          // average 4 readings
  maxWrite(0x09, 0x03);          // SpO2 mode, we only use the IR channel
  maxWrite(0x0A, 0x6F);          // 400 samples/s averaged by 4 = 100 per second
  maxWrite(0x0C, RED_LED_CURRENT);
  maxWrite(0x0D, IR_LED_CURRENT);
  maxFlush();
  return true;
}


// =====================================================
//  Heart rate detection
// =====================================================
#define PULSE_HZ       100                // samples per second
#define PULSE_WIN      (3 * PULSE_HZ)     // look at the last 3 seconds
#define LP_N           4                  // smoothing over 4 samples
#define IR_FINGER_MIN  20000              // above this = something is touching the sensor
#define IR_SAT         250000             // above this = pressing too hard
#define MIN_AMP        50                 // smaller pulse than this = no pulse
#define MAX_REL        0.08f              // bigger than 8% of the light level = movement, not a pulse
#define SNR_MIN        8                  // pulse must be 8x bigger than the noise
#define SETTLE_MS      1500               // ignore beats for 1.5 s after the finger lands
#define REFRACT_MIN    280                // two beats can't be closer than this (ms)
#define NO_BEAT_MS     3500               // no beat for 3.5 s = forget the BPM
#define IV_MIN_MS      285                // shortest believable gap between beats
#define IV_MAX_MS      1700               // longest believable gap between beats
#define IV_KEEP        8                  // how many gaps we remember
#define IV_NEEDED      4                  // gaps needed before showing a BPM
#define IV_TOLERANCE   0.30f              // a gap 30% off the median gets rejected
#define BPM_SMOOTH     0.35f              // lower = steadier number, higher = faster reaction

struct PulseDetector {
  // results the rest of the program reads
  volatile int     pubBpm = 0;
  volatile uint8_t pubCount = 0;
  volatile bool    pubFinger = false;       // finger on and signal is good
  volatile bool    pubFingerDc = false;     // something is touching the sensor
  volatile bool    pubSettling = false;
  volatile bool    pubSat = false;          // pressing too hard
  volatile bool    pubMissing = false;      // sensor not answering
  volatile bool    beatFlag = false;

  // internal stuff
  uint32_t n = 0;
  uint32_t lastBeatT = 0;
  uint32_t fingerT = 0;
  uint32_t sinceClear = 0;
  int32_t  ma[LP_N] = {};
  uint8_t  maIdx = 0;
  int32_t  maSum = 0;
  float    base = 0, dc = 0, hi = 0, lo = 0, noise = 0, s1 = 0, s2 = 0;
  float    win[PULSE_WIN] = {};
  uint16_t winIdx = 0;
  uint16_t offCount = 0;
  bool     armed = true;
  bool     started = false;
  bool     fingerOn = false;
  bool     prevFingerDc = false;
  uint16_t iv[IV_KEEP] = {};
  uint8_t  ivSpot = 0;
  uint8_t  ivCount = 0;
  uint8_t  rejects = 0;
  float    smoothBpm = 0;

  void clearWindow() {
    for (int i = 0; i < PULSE_WIN; i++) win[i] = 0;
    hi = 0;
    lo = 0;
    sinceClear = 0;
  }

  void resetBeats() {
    ivCount = 0;
    ivSpot = 0;
    rejects = 0;
    lastBeatT = 0;
    smoothBpm = 0;
  }

  // called when the sensor disappears or comes back
  void setMissing(bool missing) {
    pubMissing = missing;
    if (!missing) return;

    fingerOn = false;
    resetBeats();
    started = false;
    prevFingerDc = false;
    clearWindow();
    pubFinger = false;
    pubFingerDc = false;
    pubSettling = false;
    pubSat = false;
    pubBpm = 0;
    pubCount = 0;
  }

  // median of the stored beat gaps
  float medianIv() {
    if (ivCount == 0) return 0;

    uint16_t tmp[IV_KEEP];
    for (uint8_t i = 0; i < ivCount; i++) tmp[i] = iv[i];

    // small insertion sort
    for (uint8_t i = 1; i < ivCount; i++) {
      uint16_t v = tmp[i];
      int8_t j = i - 1;
      while (j >= 0 && tmp[j] > v) {
        tmp[j + 1] = tmp[j];
        j--;
      }
      tmp[j + 1] = v;
    }

    if (ivCount & 1) return tmp[ivCount / 2];
    return 0.5f * (tmp[ivCount / 2 - 1] + tmp[ivCount / 2]);
  }

  // add a new gap between two beats (in ms) and update the BPM
  void addInterval(uint32_t ms) {
    if (ms < IV_MIN_MS || ms > IV_MAX_MS) return;       // not a real heartbeat gap

    if (ivCount >= 3) {
      float med = medianIv();
      // skip one odd gap (missed or double-counted beat),
      // but if it keeps happening the heart rate really changed, so accept it
      if (fabsf((float)ms - med) > med * IV_TOLERANCE) {
        if (++rejects < 3) return;
        ivCount = 0;
        ivSpot = 0;
        smoothBpm = 0;
      }
    }
    rejects = 0;

    iv[ivSpot] = (uint16_t)ms;
    ivSpot = (ivSpot + 1) % IV_KEEP;
    if (ivCount < IV_KEEP) ivCount++;

    // average only the gaps close to the median
    float med = medianIv();
    float sum = 0;
    uint8_t used = 0;
    for (uint8_t i = 0; i < ivCount; i++) {
      if (fabsf((float)iv[i] - med) <= med * 0.2f) {
        sum += iv[i];
        used++;
      }
    }
    float avg = used ? sum / used : med;
    float bpm = 60000.0f / avg;

    if (smoothBpm <= 0) smoothBpm = bpm;
    else smoothBpm += (bpm - smoothBpm) * BPM_SMOOTH;
  }

  // feed one IR sample (called every 10 ms)
  void update(uint32_t irRaw) {
    int32_t ir = (int32_t)irRaw;
    n++;
    uint32_t t = n * (1000 / PULSE_HZ);         // time in ms, counted from the samples

    // first sample: fill all the filters with it
    if (!started) {
      for (int i = 0; i < LP_N; i++) ma[i] = ir;
      maSum = LP_N * ir;
      base = dc = s1 = s2 = (float)ir;
      started = true;
      clearWindow();
    }

    // smooth the signal
    maSum += ir - ma[maIdx];
    ma[maIdx] = ir;
    maIdx = (maIdx + 1) % LP_N;
    float s = maSum / (float)LP_N;

    // slow average of the light level, tells us if something is on the sensor
    dc += (s - dc) * (1.0f / 50.0f);
    bool fingerDc = dc > IR_FINGER_MIN;
    bool sat = dc > IR_SAT;

    // something just touched the sensor, start fresh
    if (fingerDc && !prevFingerDc) {
      base = s;
      s1 = s2 = s;
      noise = 0;
      clearWindow();
    }
    prevFingerDc = fingerDc;

    // baseline follows fast while searching for a finger, slow once we have one
    base += (s - base) * (fingerOn ? (1.0f / 100.0f) : (1.0f / 25.0f));

    // noise level (the second difference ignores the slow pulse wave)
    noise += (fabsf(s - 2 * s1 + s2) - noise) * (1.0f / 100.0f);
    s2 = s1;
    s1 = s;

    // more blood = less reflected light, so flip it to make a beat go UP
    float wave = base - s;

    // keep the last 3 seconds and find the highest and lowest point
    win[winIdx] = wave;
    winIdx = (winIdx + 1) % PULSE_WIN;
    if (sinceClear < 100000) sinceClear++;

    if (n % 5 == 0) {                           // 20 times per second is enough
      float h = win[0];
      float l = win[0];
      for (int i = 1; i < PULSE_WIN; i++) {
        if (win[i] > h) h = win[i];
        if (win[i] < l) l = win[i];
      }
      hi = h;
      lo = l;
    }
    float height = hi - lo;                     // how big the pulse is

    // is there a finger? Easy to start, harder to lose (so it doesn't flicker)
    bool okEnter = (sinceClear > 100 && height > MIN_AMP && height < dc * MAX_REL && height > SNR_MIN * noise);
    bool okStay  = (height > MIN_AMP * 0.6f && height < dc * MAX_REL * 1.5f && height > SNR_MIN * 0.6f * noise);

    if (!fingerDc || sat) {
      if (fingerOn) {
        fingerOn = false;
        resetBeats();
      }
      offCount = 0;
    } else if (!fingerOn) {
      if (okEnter) {
        fingerOn = true;
        fingerT = t;
        offCount = 0;
        resetBeats();
        armed = false;
      }
    } else {
      if (okStay) {
        offCount = 0;
      } else if (++offCount > PULSE_HZ) {       // bad signal for a whole second
        fingerOn = false;
        resetBeats();
      }
    }

    // a beat = the wave rising past upperLine, then we wait for it to drop under lowerLine
    float upperLine = lo + 0.65f * height;
    float lowerLine = lo + 0.35f * height;

    bool settling = fingerOn && (t - fingerT < SETTLE_MS);

    if (fingerOn) {
      if (settling) {
        // finger just landed, let the signal calm down first
        armed = (wave < lowerLine);
        lastBeatT = 0;
      } else {
        // the "too soon for another beat" time follows the heart rate
        uint32_t refractory = REFRACT_MIN;
        if (ivCount >= 3) {
          uint32_t fromMedian = (uint32_t)(medianIv() * 0.6f);
          if (fromMedian > refractory) refractory = fromMedian;
        }

        if (armed && wave > upperLine && (lastBeatT == 0 || t - lastBeatT > refractory)) {
          armed = false;
          if (lastBeatT != 0) addInterval(t - lastBeatT);
          lastBeatT = t;
          beatFlag = true;
        } else if (!armed && wave < lowerLine) {
          armed = true;
        }

        if (lastBeatT && t - lastBeatT > NO_BEAT_MS) resetBeats();
      }
    } else {
      armed = true;
    }

    // publish the results
    pubBpm = (int)(smoothBpm + 0.5f);
    pubCount = ivCount;
    pubFinger = fingerOn;
    pubSettling = settling;
    pubFingerDc = fingerDc && !sat;
    pubSat = fingerDc && sat;
  }
};

PulseDetector pulse;
uint32_t beatFlashUntil = 0;

// true when we have a real BPM we can trust
bool bpmReady() {
  return maxOk && pulse.pubFinger && !pulse.pubSettling && pulse.pubCount >= IV_NEEDED && pulse.pubBpm > 0;
}

// read the new samples from the sensor and give them to the detector
void maxService() {
  static uint32_t lastTry = 0;

  // sensor missing: try to find it again every second
  if (!maxOk) {
    if (millis() - lastTry > 1000) {
      lastTry = millis();
      if (maxBegin()) {
        maxOk = true;
        maxFails = 0;
        pulse.setMissing(false);
      }
    }
    return;
  }

  // read the write pointer, overflow counter and read pointer
  uint8_t p[3];
  if (!maxRead(0x04, p, 3)) {
    if (++maxFails >= 5) {
      maxOk = false;
      pulse.setMissing(true);
    }
    return;
  }
  maxFails = 0;

  uint8_t waiting = (p[0] - p[2]) & 0x1F;       // samples waiting in the buffer
  if (p[1]) waiting = 32;

  while (waiting) {
    uint8_t chunk = waiting > 4 ? 4 : waiting;
    uint8_t buf[24];
    if (!maxRead(0x07, buf, chunk * 6)) {
      maxFails++;
      return;
    }
    for (uint8_t i = 0; i < chunk; i++) {
      // each sample is 6 bytes (red + IR), we only want the IR half
      uint32_t ir = (((uint32_t)buf[i * 6 + 3] << 16) | ((uint32_t)buf[i * 6 + 4] << 8) | buf[i * 6 + 5]) & 0x3FFFF;
      pulse.update(ir);
      if (pulse.beatFlag) {
        pulse.beatFlag = false;
        beatFlashUntil = millis() + 120;
      }
    }
    waiting -= chunk;
  }
}


// =====================================================
//  Alert (red LED + buzzer)
// =====================================================
bool alertOn = false;
uint32_t outSince = 0;

void buzzerSet(bool on) {
  static bool state = false;
  if (on == state) return;                      // nothing to change
  state = on;
  if (on) tone(PIN_BUZZER, BUZZER_FREQ);
  else noTone(PIN_BUZZER);
}

void alertService() {
  // no finger or still measuring: everything off
  if (!bpmReady()) {
    alertOn = false;
    outSince = 0;
    digitalWrite(PIN_LED_R, LOW);
    buzzerSet(false);
    return;
  }

  int bpm = pulse.pubBpm;

  if (!alertOn) {
    if (bpm < BPM_LOW || bpm > BPM_HIGH) {
      if (!outSince) outSince = millis();
      if (millis() - outSince >= ALERT_ON_MS) alertOn = true;
    } else {
      outSince = 0;
    }
  } else if (bpm >= BPM_LOW + ALERT_HYST && bpm <= BPM_HIGH - ALERT_HYST) {
    alertOn = false;
    outSince = 0;
  }

  if (alertOn) {
    digitalWrite(PIN_LED_R, HIGH);
    buzzerSet((millis() / 250) % 2 == 0);       // beep on/off every 250 ms
  } else {
    digitalWrite(PIN_LED_R, LOW);
    buzzerSet(false);
  }
}


// =====================================================
//  Screen
// =====================================================
void showMsg(const char* a, const char* b = "", const char* c = "") {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println(a);
  display.setCursor(0, 24);
  display.println(b);
  display.setCursor(0, 48);
  display.println(c);
  display.display();
}

void drawScreen() {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // top line
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("SENDER");
  display.setCursor(66, 0);
  display.print(wifiOk ? "WiFi:uu OK" : "WiFi: --");

  if (bpmReady()) {
    // big BPM number
    display.setTextSize(4);
    display.setCursor(4, 16);
    display.print(pulse.pubBpm);
    display.setTextSize(2);
    display.setCursor(92, 32);
    display.print("BPM");

    if (alertOn) {
      display.setTextSize(1);
      display.setCursor(86, 16);
      display.print(pulse.pubBpm < BPM_LOW ? "LOW" : "HIGH");
    }
  } else {
    // tell the user what is going on
    display.setTextSize(1);
    display.setCursor(0, 24);

    if (!maxOk) {
      display.print("MAX30102 not found");
      display.setCursor(0, 36);
      display.print("check the wires");
    } else if (pulse.pubSat) {
      display.print("Too much signal");
      display.setCursor(0, 36);
      display.print("press lighter");
    } else if (!pulse.pubFingerDc) {
      display.print("Place finger on");
      display.setCursor(0, 36);
      display.print("the sensor");
    } else if (!pulse.pubFinger || pulse.pubSettling) {
      display.print("Hold still...");
    } else {
      display.print("Measuring...");
    }
  }

  // little dot that blinks on every beat
  if (millis() < beatFlashUntil) display.fillCircle(118, 20, 4, SSD1306_WHITE);

  // bottom line
  display.setTextSize(1);
  display.setCursor(0, 56);
  display.print(paired ? "Receiver: linked" : "Searching receiver");

  display.display();
}


// =====================================================
//  Power button (press = off, press again = on)
//  "Off" is really deep sleep, the button wakes it up.
// =====================================================
bool btnDown() {
  return digitalRead(PIN_BTN) == LOW;
}

// wait until the button is let go (and stays let go)
void waitRelease() {
  uint32_t start = millis();
  uint32_t upSince = 0;

  while (millis() - start < 5000) {
    if (btnDown()) {
      upSince = 0;
    } else {
      if (!upSince) upSince = millis();
      if (millis() - upSince >= 50) return;
    }
    delay(5);
  }
}

void sleepNow() {
  // make sure the LED and buzzer stay off while sleeping
  buzzerSet(false);
  pinMode(PIN_LED_R, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  gpio_hold_en((gpio_num_t)PIN_LED_R);
  gpio_hold_en((gpio_num_t)PIN_BUZZER);

  // the button wakes us up when it pulls GPIO4 low
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BTN, 0);
  rtc_gpio_init((gpio_num_t)PIN_BTN);
  rtc_gpio_set_direction((gpio_num_t)PIN_BTN, RTC_GPIO_MODE_INPUT_ONLY);
  rtc_gpio_pulldown_dis((gpio_num_t)PIN_BTN);
  rtc_gpio_pullup_en((gpio_num_t)PIN_BTN);

  esp_deep_sleep_start();
}

void powerOff() {
  showMsg("Turning off...", "click to turn on");
  delay(600);
  waitRelease();                                // if still held, it would wake up right away

  maxWrite(0x09, 0x80);                         // put the sensor in shutdown to save battery
  display.clearDisplay();
  display.display();
  display.ssd1306_command(SSD1306_DISPLAYOFF);
  delay(100);
  sleepNow();
}

void powerButtonService() {
  static uint32_t downSince = 0;

  if (!btnDown()) {
    downSince = 0;
    return;
  }
  if (!downSince) downSince = millis();
  if (millis() - downSince >= DEBOUNCE_MS) powerOff();
}

// first thing in setup()
void powerOnCheck() {
  // let go of the pins that were locked during sleep
  gpio_hold_dis((gpio_num_t)PIN_LED_R);
  gpio_hold_dis((gpio_num_t)PIN_BUZZER);
  rtc_gpio_deinit((gpio_num_t)PIN_BTN);
  pinMode(PIN_BTN, INPUT_PULLUP);

  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) {
    // woken by the button, check it wasn't just noise
    uint32_t t = millis();
    while (btnDown() && millis() - t < DEBOUNCE_MS) delay(2);
    if (millis() - t < DEBOUNCE_MS) sleepNow();
  }

  waitRelease();                                // so this same press doesn't turn it off again
}


// =====================================================
//  WiFi
// =====================================================
void wifiBegin() {
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  wifiConnecting = true;
  wifiStart = millis();
  wifiLastTry = wifiStart;
}

// retries every 60 s, but only while we are not linked to the receiver
void wifiService() {
  if (WiFi.status() == WL_CONNECTED) {
    wifiOk = true;
    wifiConnecting = false;
    return;
  }

  wifiOk = false;

  if (wifiConnecting) {
    if (millis() - wifiStart > 10000) {         // give up after 10 s
      WiFi.disconnect(false);
      wifiConnecting = false;
    }
    return;
  }

  if (!paired && millis() - wifiLastTry > 60000) wifiBegin();
}


// =====================================================
//  ESP-NOW
// =====================================================
bool addPeer(const uint8_t* mac) {
  if (esp_now_is_peer_exist(mac)) return true;

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = 0;                             // 0 = use whatever channel we're on
  peer.encrypt = false;
  peer.ifidx = WIFI_IF_STA;
  return esp_now_add_peer(&peer) == ESP_OK;
}

static void handleRx(const uint8_t* mac, const uint8_t* data, int len) {
  if (len != sizeof(Packet)) return;

  const Packet* p = (const Packet*)data;
  if (p->magic != MAGIC || p->type != PKT_ACK) return;

  memcpy(ackMac, mac, 6);
  lastAck = millis();
  gotAck = true;
}

// the callback looks different depending on the ESP32 core version
#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onRecv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
  handleRx(info->src_addr, data, len);
}
#else
void onRecv(const uint8_t* mac, const uint8_t* data, int len) {
  handleRx(mac, data, len);
}
#endif

void sendPacket(const uint8_t* mac, uint8_t type, uint8_t bpm, uint8_t valid) {
  Packet p = {MAGIC, type, bpm, valid, seqNo++};
  esp_now_send(mac, (uint8_t*)&p, sizeof(p));
}

void linkService() {
  // the receiver answered
  if (gotAck) {
    gotAck = false;
    if (!paired || memcmp(ackMac, receiverMac, 6) != 0) {
      memcpy(receiverMac, ackMac, 6);
      addPeer(receiverMac);
      paired = true;
    }
  }

  // no answer for 4 s = receiver is gone
  if (paired && millis() - lastAck > 4000) paired = false;

  uint32_t now = millis();

  if (!paired) {
    // keep shouting "anyone there?" until the receiver answers
    if (now - lastBeacon >= 150) {
      sendPacket(BROADCAST_MAC, PKT_REQ, 0, 0);
      lastBeacon = now;
    }
    // not on WiFi, so jump between channels to let the receiver hear us
    if (!wifiOk && !wifiConnecting && now - lastHop >= 450) {
      channel = channel % 13 + 1;
      esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
      lastHop = now;
    }
  } else if (now - lastSend >= 500) {
    // linked: send the BPM twice a second
    bool valid = bpmReady();
    sendPacket(receiverMac, PKT_DATA, valid ? (uint8_t)pulse.pubBpm : 0, valid);
    lastSend = now;
  }
}


// =====================================================
//  setup and loop
// =====================================================
void setup() {
  powerOnCheck();
  Serial.begin(115200);

  pinMode(PIN_LED_R, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);

  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) Serial.println("OLED not found");
  showMsg("Sender starting...");

  // sensor
  maxOk = maxBegin();
  if (!maxOk) {
    showMsg("MAX30102 not found", "check SDA/SCL/3V3", "continuing...");
    delay(1200);
    pulse.setMissing(true);
  }
  Serial.println(maxOk ? "MAX30102 ready" : "MAX30102 NOT found");

  // WiFi (wait up to 8 s)
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);                         // keep the radio listening so we don't miss replies
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);

  showMsg("Searching WiFi:", WIFI_SSID, "please wait...");
  wifiBegin();
  while (millis() - wifiStart < 8000 && WiFi.status() != WL_CONNECTED) {
    delay(100);
    powerButtonService();
  }

  if (WiFi.status() == WL_CONNECTED) {
    wifiOk = true;
    showMsg("WiFi connected", WIFI_SSID);
  } else {
    WiFi.disconnect(false);
    showMsg("WiFi not found", "continuing with", "ESP-NOW only");
  }
  wifiConnecting = false;
  delay(800);

  // ESP-NOW
  if (esp_now_init() != ESP_OK) {
    showMsg("ESP-NOW failed");
    delay(2000);
    ESP.restart();
  }
  esp_now_register_recv_cb(onRecv);
  addPeer(BROADCAST_MAC);
  if (!wifiOk) esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);

  if (maxOk) maxFlush();                        // drop samples collected while WiFi was starting

  Serial.print("Sender MAC: ");
  Serial.println(WiFi.macAddress());
}

void loop() {
  powerButtonService();
  maxService();
  wifiService();
  linkService();
  alertService();

  if (millis() - lastDraw >= 250) {
    drawScreen();
    lastDraw = millis();
  }
}
