/*
  Heart rate bracelet - sender side
  Board: ESP32-C3 Super Mini, SSD1306 OLED (128x64, I2C), MAX30102 pulse sensor

  What it does:
   - reads the pulse sensor and works out: heart rate (BPM), rhythm, HRV, beat gap and signal quality
     (and SpO2 when the MAX30102 is used)
   - shows the readings as soon as a few beats are counted
   - the page button (GPIO5) changes the second value on the screen (page 8 = rhythm graph)
   - joins the WiFi called "uu" and sends all values to the website every 0.5 s
   - sends the BPM and the rhythm to the receiver bracelet over ESP-NOW AT THE SAME TIME
     (ESP-NOW and WiFi share one radio, so both always use the router's WiFi channel;
      the channel is shown on the OLED bottom line as "CH n" and printed on the Serial Monitor)
   - BPM under 55 or over 120: red LED + buzzer

  Wiring (ESP32-C3 Super Mini):
   OLED:         VDD = 3V3, GND = GND, SDA = GPIO8, SCK = GPIO9
   MAX30102:     VIN = 3V3, GND = GND, SDA = GPIO8, SCL = GPIO9  (USE_MAX30102 = 1)
     or analog pulse sensor: - = GND, + = 3V3, S = GPIO3         (USE_MAX30102 = 0)
   Passive buzzer + = GPIO1, - = GND
   Red LED + = GPIO2, LED - -> resistor -> GND
   Power button: GPIO4 and GND
   Page button:  GPIO5 and GND
   Battery: LiPo -> TP4056 B+ / B-, TP4056 OUT+ -> 5V pin, OUT- -> GND
   !! Disconnect the battery from the 5V pin before plugging USB into the ESP32 !!

  PlatformIO: put this file in src/ and platformio.ini in the project folder

  Note: this is a school project sensor, the values are NOT medical measurements.
  The analog pulse sensor can not measure SpO2, so it sends spo2 = 0 (website shows "--").
*/

// ===== WHICH PULSE SENSOR DO YOU HAVE? =====
//  0 = analog pulse sensor with 3 wires (-, +, S)  -> S on GPIO3
//  1 = MAX30102 module (I2C)
#define USE_MAX30102 1

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <freertos/semphr.h>
#if USE_MAX30102
#include <MAX30105.h>       // MAX30102 driver (the SparkFun library calls it MAX30105)
#include "spo2_algorithm.h" // SpO2 maths from the same library (keep this include LAST)
#endif

// pins
#define PIN_SDA 8
#define PIN_SCL 9
#define PIN_PULSE 3
#define PIN_BUZZER 1
#define PIN_LED_R 2
#define PIN_BTN 4  // power button (GPIO0-5 can wake the C3 from deep sleep)
#define PIN_PAGE 5 // page button

// alert settings
#define BPM_LOW 55
#define BPM_HIGH 120
#define ALERT_ON_MS 2000
#define ALERT_HYST 2
#define BUZZER_FREQ 2500

#define DEBOUNCE_MS 40

// wifi
const char *WIFI_SSID = "uu";
const char *WIFI_PASS = "12345678";

// website
const char *SITE_URL = "https://uu1nashat.pythonanywhere.com/api/data";
const char *DEVICE_ID = "1111";
const char *DEVICE_KEY = "k7Q2xM9pTz4Wn8Rb"; // must be the SAME in flask_app.py
#define UPLOAD_MS 500
volatile bool siteOk = false;

// the message we send to the receiver
#define MAGIC 0xB7
enum : uint8_t
{
  PKT_REQ = 1,
  PKT_DATA = 2,
  PKT_ACK = 3
};

typedef struct __attribute__((packed))
{
  uint8_t magic;
  uint8_t type;
  uint8_t bpm;
  uint8_t valid;
  uint8_t seq;
  uint8_t rhythm; // 0 = not known, 1 = regular, 2 = irregular
} Packet;

const uint8_t BROADCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

Adafruit_SSD1306 display(128, 64, &Wire, -1);

// wifi state
bool wifiOk = false;
bool wifiConnecting = false;
uint32_t wifiStart = 0;
uint32_t wifiLastTry = 0;
uint8_t routerCh = 0;  // channel of the router (0 = not known yet)
uint8_t wifiFails = 0; // failed connect tries in a row

// esp-now state
uint8_t receiverMac[6] = {0};
bool paired = false;
uint8_t seqNo = 0;
volatile bool gotAck = false;
volatile uint32_t lastAck = 0;
uint8_t ackMac[6];
uint8_t channel = 1; // channel the radio is on (follows the router when WiFi is connected)

uint32_t lastBeacon = 0;
uint32_t lastHop = 0;
uint32_t lastSend = 0;
uint32_t lastDraw = 0;

static inline float clampf(float v, float lo, float hi)
{
  return v < lo ? lo : (v > hi ? hi : v);
}

#ifdef CONFIG_FREERTOS_UNICORE
#define SENSOR_CORE 0
#else
#define SENSOR_CORE 1
#endif

// =====================================================
//  Heart rate + SpO2 from the sensor
// =====================================================
#if USE_MAX30102
#define SENSOR_BRIGHTNESS 60
#define SENSOR_SPS 50
#define PULSE_INVERT 1
#define FINGER_ON_IR 50000
#define FINGER_OFF_IR 30000
#define SAT_IR 250000
#define LP_N 2
#define MIN_AMP 60
#define MAX_AMP 30000
#define SNR_MIN 5
#else
#define SENSOR_SPS 100
#define PULSE_INVERT 0
#define FINGER_ON_IR 30
#define FINGER_OFF_IR 20
#define SAT_IR 4060
#define LP_N 4
#define MIN_AMP 25   // smaller pulse than this = no pulse
#define MAX_AMP 1800 // bigger than this = movement
#define SNR_MIN 4
#endif
#define SENSOR_MS (1000 / SENSOR_SPS)

// realistic limits
#define READY_BPM_MIN 40
#define READY_BPM_MAX 180
#define BPM_MAX_SLEW 3.0f    // shown BPM changes at most 3 per second
#define JUMP_TOL 0.25f       // a change bigger than 25% ...
#define JUMP_CONFIRM_MS 3000 // ... must stay this long to be accepted
#define HOLD_MS 8000

// beat rules
#if USE_MAX30102
#define REFRACT_MIN 280
#define IV_MIN_MS 285
#define IV_MAX_MS 1700
#define IV_TOLERANCE 0.30f
#define BPM_SMOOTH 0.35f
#else
#define LP_ALPHA 0.20f
#define REFRACT_MIN 380
#define IV_MIN_MS 400  // 150 BPM
#define IV_MAX_MS 1500 // 40 BPM
#define IV_TOLERANCE 0.30f
#define BPM_SMOOTH 0.25f
#define SLOPE_MIN_FRAC 0.5f // ignores the small second bump of a heartbeat
#endif
#define REFRACT_MAX 600

#define IV_NEEDED 2       // gaps needed before showing a BPM (3 beats)
#define FIRST_MATCH 0.20f // the first 2 gaps must be within 20% of each other (stops numbers from noise)
#define IV_CHECK_FROM 2

#define PULSE_HZ SENSOR_SPS
#define PULSE_WIN (3 * PULSE_HZ)
#define SETTLE_MS 500
#define NO_BEAT_MS 3500
#define IV_KEEP 8
#define HRV_KEEP 20
#define IV_HIST 32   // beat gaps kept for the rhythm graph (page 8)
#define HRV_NEEDED 4 // gaps needed before showing HRV and rhythm
#define RHYTHM_IRREG 0.20f

#define SPO2_LEN 100
#define SPO2_STEP 25
#define SPO2_DECIM (SENSOR_SPS / 25)
#define SPO2_MIN_OK 80
#define SPO2_HOLD_MS 8000

struct PulseDetector
{
  volatile int pubBpm = 0;
  volatile uint8_t pubCount = 0;
  volatile bool pubTouch = false;
  volatile bool pubFinger = false;
  volatile bool pubSettling = false;
  volatile bool pubSaturated = false;
  volatile bool beatFlag = false;

  uint8_t pubSpo2 = 0;
  uint8_t pubQuality = 0;
  uint16_t pubLastIv = 0;
  uint16_t pubIvHist[IV_HIST] = {}; // newest beat gaps, for the rhythm graph
  uint8_t pubIvHistPos = 0;
  uint8_t pubIvHistN = 0;
  float pubRmssd = 0;
  uint8_t pubRhythm = 0; // 0 = not known, 1 = regular, 2 = irregular
  uint32_t pubIr = 0;
  uint32_t pubRed = 0;
  uint16_t pubAmp = 0;
  int pubBeatBpm = 0;

  uint32_t n = 0;
  uint32_t lastBeatT = 0;
  uint32_t fingerT = 0;
  uint32_t sinceClear = 0;
  int32_t ma[LP_N] = {};
  uint8_t maIdx = 0;
  int32_t maSum = 0;
  float base = 0, hi = 0, lo = 0, noise = 0, s1 = 0, s2 = 0;
  float lp1 = 0, lp2 = 0;
  float win[PULSE_WIN] = {};
  uint16_t winIdx = 0;
  uint16_t offCount = 0;
  bool armed = true;
  bool started = false;
  bool touch = false;
  bool fingerOn = false;
  uint16_t iv[IV_KEEP] = {};
  uint8_t ivSpot = 0;
  uint8_t ivCount = 0;
  uint8_t rejects = 0;
  float smoothBpm = 0;
  float shownBpm = 0;
  float jumpRef = 0;
  uint32_t jumpSince = 0;
  uint32_t lastAgreeT = 0;
  float slopeRef = 0;
  uint16_t hrv[HRV_KEEP] = {};
  uint8_t hrvCount = 0;
  float qualSmooth = 0;
  float prevWave = 0;
  uint32_t prevT = 0;

  uint32_t irRing[SPO2_LEN] = {};
  uint32_t redRing[SPO2_LEN] = {};
  uint8_t ringPos = 0;
  uint16_t ringFilled = 0;
  uint8_t sinceCalc = 0;
  uint32_t accIr = 0, accRed = 0;
  uint8_t accN = 0;
  uint8_t spo2Hist[5] = {};
  uint8_t spo2HistN = 0, spo2HistPos = 0;
  uint8_t spo2Val = 0;
  uint32_t lastSpo2T = 0;

  void clearWindow()
  {
    for (int i = 0; i < PULSE_WIN; i++)
      win[i] = 0;
    hi = 0;
    lo = 0;
    sinceClear = 0;
  }

  void resetBeats()
  {
    ivCount = 0;
    ivSpot = 0;
    rejects = 0;
    lastBeatT = 0;
    smoothBpm = 0;
    shownBpm = 0;
    jumpRef = 0;
    slopeRef = 0;
    hrvCount = 0;
    pubRmssd = 0;
    pubRhythm = 0;
    pubLastIv = 0;
    pubIvHistN = 0;
    pubIvHistPos = 0;
  }

  void resetSpo2()
  {
    ringPos = 0;
    ringFilled = 0;
    sinceCalc = 0;
    accIr = 0;
    accRed = 0;
    accN = 0;
    spo2HistN = 0;
    spo2HistPos = 0;
    spo2Val = 0;
  }

  float medianIv()
  {
    if (ivCount == 0)
      return 0;

    uint16_t tmp[IV_KEEP];
    for (uint8_t i = 0; i < ivCount; i++)
      tmp[i] = iv[i];

    for (uint8_t i = 1; i < ivCount; i++)
    {
      uint16_t v = tmp[i];
      int8_t j = i - 1;
      while (j >= 0 && tmp[j] > v)
      {
        tmp[j + 1] = tmp[j];
        j--;
      }
      tmp[j + 1] = v;
    }

    if (ivCount & 1)
      return tmp[ivCount / 2];
    return 0.5f * (tmp[ivCount / 2 - 1] + tmp[ivCount / 2]);
  }

  // are the newest two gaps about the same? (only used before the first number is shown)
  bool lastTwoAgree()
  {
    float a = iv[(ivSpot + IV_KEEP - 1) % IV_KEEP];
    float b = iv[(ivSpot + IV_KEEP - 2) % IV_KEEP];
    return fabsf(a - b) <= FIRST_MATCH * a;
  }

  // HRV (RMSSD) and rhythm. ms = 0 means "a beat was lost here"
  void pushHrv(uint32_t ms)
  {
    if (ms == 0 && (hrvCount == 0 || hrv[hrvCount - 1] == 0))
      return;

    if (hrvCount < HRV_KEEP)
    {
      hrv[hrvCount++] = (uint16_t)ms;
    }
    else
    {
      for (uint8_t i = 1; i < HRV_KEEP; i++)
        hrv[i - 1] = hrv[i];
      hrv[HRV_KEEP - 1] = (uint16_t)ms;
    }

    uint8_t good = 0, pairs = 0;
    float total = 0, sum = 0;
    for (uint8_t i = 0; i < hrvCount; i++)
    {
      if (hrv[i] == 0)
        continue;
      good++;
      total += hrv[i];
      if (i > 0 && hrv[i - 1] != 0)
      {
        float d = (float)hrv[i] - (float)hrv[i - 1];
        sum += d * d;
        pairs++;
      }
    }

    if (good >= HRV_NEEDED && pairs >= 2)
    {
      pubRmssd = sqrtf(sum / pairs);
      float meanIv = total / good;
      pubRhythm = (pubRmssd / meanIv > RHYTHM_IRREG) ? 2 : 1;
    }
    else
    {
      pubRmssd = 0;
      pubRhythm = 0;
    }
  }

  void addInterval(uint32_t ms)
  {
    if (ms < IV_MIN_MS || ms > IV_MAX_MS)
    {
      pushHrv(0);
      return;
    }

    if (ivCount >= IV_CHECK_FROM)
    {
      float med = medianIv();
      if (fabsf((float)ms - med) > med * IV_TOLERANCE)
      {
        if (++rejects < 3)
        {
          pushHrv(0);
          return;
        }
        ivCount = 0;
        ivSpot = 0;
        smoothBpm = 0;
        hrvCount = 0;
      }
    }
    rejects = 0;

    iv[ivSpot] = (uint16_t)ms;
    ivSpot = (ivSpot + 1) % IV_KEEP;
    if (ivCount < IV_KEEP)
      ivCount++;

    pubLastIv = (uint16_t)ms;
    pubIvHist[pubIvHistPos] = (uint16_t)ms;
    pubIvHistPos = (pubIvHistPos + 1) % IV_HIST;
    if (pubIvHistN < IV_HIST)
      pubIvHistN++;
    pushHrv(ms);

    float med = medianIv();
    float sum = 0;
    uint8_t used = 0;
    for (uint8_t i = 0; i < ivCount; i++)
    {
      if (fabsf((float)iv[i] - med) <= med * 0.2f)
      {
        sum += iv[i];
        used++;
      }
    }
    float avg = used ? sum / used : med;
    float bpm = 60000.0f / avg;

    if (smoothBpm <= 0 || ivCount <= 3)
      smoothBpm = bpm;
    else
      smoothBpm += (bpm - smoothBpm) * BPM_SMOOTH;
  }

  void calcSpo2(uint32_t t)
  {
#if !USE_MAX30102
    (void)t;
    return;
#else
    static uint32_t irBuf[SPO2_LEN];
    static uint32_t redBuf[SPO2_LEN];
    for (int i = 0; i < SPO2_LEN; i++)
    {
      int idx = (ringPos + i) % SPO2_LEN;
      irBuf[i] = irRing[idx];
      redBuf[i] = redRing[idx];
    }

    int32_t spo2 = 0, hr = 0;
    int8_t spo2Ok = 0, hrOk = 0;
    maxim_heart_rate_and_oxygen_saturation(irBuf, SPO2_LEN, redBuf, &spo2, &spo2Ok, &hr, &hrOk);

    if (!spo2Ok || spo2 < SPO2_MIN_OK || spo2 > 100)
      return;

    spo2Hist[spo2HistPos] = (uint8_t)spo2;
    spo2HistPos = (spo2HistPos + 1) % 5;
    if (spo2HistN < 5)
      spo2HistN++;

    uint8_t tmp[5];
    for (uint8_t i = 0; i < spo2HistN; i++)
      tmp[i] = spo2Hist[i];
    for (uint8_t i = 1; i < spo2HistN; i++)
    {
      uint8_t v = tmp[i];
      int8_t j = i - 1;
      while (j >= 0 && tmp[j] > v)
      {
        tmp[j + 1] = tmp[j];
        j--;
      }
      tmp[j + 1] = v;
    }
    spo2Val = tmp[spo2HistN / 2];
    lastSpo2T = t;
#endif
  }

  void update(uint32_t ir, uint32_t red, uint32_t t)
  {
    int32_t x = (int32_t)ir;
    n++;
    pubIr = ir;
    pubRed = red;
    pubSaturated = (ir >= SAT_IR);

    if (!started)
    {
      for (int i = 0; i < LP_N; i++)
        ma[i] = x;
      maSum = LP_N * x;
      base = s1 = s2 = (float)x;
      lp1 = lp2 = (float)x;
      started = true;
      clearWindow();
    }

    maSum += x - ma[maIdx];
    ma[maIdx] = x;
    maIdx = (maIdx + 1) % LP_N;
    float sm = maSum / (float)LP_N;
    float s = sm;
#if !USE_MAX30102
    lp1 += (sm - lp1) * LP_ALPHA;
    lp2 += (lp1 - lp2) * LP_ALPHA;
    s = lp2;
#endif

    bool wasTouch = touch;
    if (!touch)
    {
      if (s > FINGER_ON_IR)
        touch = true;
    }
    else if (s < FINGER_OFF_IR)
    {
      touch = false;
    }
    if (touch != wasTouch)
    {
      base = s1 = s2 = s;
      lp1 = lp2 = s;
      noise = 0;
      clearWindow();
      resetBeats();
      resetSpo2();
      fingerOn = false;
      offCount = 0;
      armed = true;
      qualSmooth = 0;
    }

    float follow = fingerOn ? (1.0f / (0.6f * PULSE_HZ)) : (1.0f / (0.4f * PULSE_HZ));
    base += (s - base) * follow;

    noise += (fabsf(sm - 2 * s1 + s2) - noise) * (1.0f / PULSE_HZ);
    s2 = s1;
    s1 = sm;

#if PULSE_INVERT
    float wave = base - s;
#else
    float wave = s - base;
#endif

    win[winIdx] = wave;
    winIdx = (winIdx + 1) % PULSE_WIN;
    if (sinceClear < 100000)
      sinceClear++;

    if (n % 3 == 0)
    {
      float h = win[0];
      float l = win[0];
      for (int i = 1; i < PULSE_WIN; i++)
      {
        if (win[i] > h)
          h = win[i];
        if (win[i] < l)
          l = win[i];
      }
      hi = h;
      lo = l;
    }
    float height = hi - lo;

    bool okEnter = (touch && sinceClear > PULSE_HZ && height > MIN_AMP && height < MAX_AMP && height > SNR_MIN * noise);
    bool okStay = (touch && height > MIN_AMP * 0.5f && height < MAX_AMP * 1.5f && height > SNR_MIN * 0.5f * noise);

    if (!touch)
    {
      fingerOn = false;
      offCount = 0;
    }
    else if (!fingerOn)
    {
      if (okEnter)
      {
        fingerOn = true;
        fingerT = t;
        offCount = 0;
        resetBeats();
        armed = false;
      }
    }
    else
    {
      if (okStay)
      {
        offCount = 0;
      }
      else if (++offCount > PULSE_HZ)
      {
        fingerOn = false;
        resetBeats();
      }
    }

    float upperLine = lo + 0.65f * height;
    float lowerLine = lo + 0.35f * height;

    bool settling = fingerOn && (t - fingerT < SETTLE_MS);

    if (fingerOn)
    {
      if (settling)
      {
        armed = (wave < lowerLine);
        lastBeatT = 0;
      }
      else
      {
        uint32_t refractory = REFRACT_MIN;
        if (ivCount >= 3)
        {
          uint32_t fromMedian = (uint32_t)(medianIv() * 0.6f);
          if (fromMedian > refractory)
            refractory = fromMedian;
          if (refractory > REFRACT_MAX)
            refractory = REFRACT_MAX;
        }

        if (armed && wave > upperLine && (lastBeatT == 0 || t - lastBeatT > refractory))
        {
          armed = false;
          float dw = wave - prevWave;
          bool bump = false;
#if !USE_MAX30102
          if (dw > 0 && prevWave < upperLine)
          {
            if (slopeRef > 0 && dw < SLOPE_MIN_FRAC * slopeRef)
            {
              bump = true;
              slopeRef *= 0.85f;
            }
            else
            {
              slopeRef = (slopeRef > 0) ? slopeRef + (dw - slopeRef) * 0.3f : dw;
            }
          }
#endif
          if (!bump)
          {
            uint32_t tb = t;
            if (t > prevT && dw > 0 && prevWave < upperLine)
              tb = prevT + (uint32_t)((upperLine - prevWave) / dw * (float)(t - prevT) + 0.5f);
            if (lastBeatT != 0 && tb > lastBeatT)
              addInterval(tb - lastBeatT);
            lastBeatT = tb;
            beatFlag = true;
          }
        }
        else if (!armed && wave < lowerLine)
        {
          armed = true;
        }

        if (lastBeatT && t - lastBeatT > NO_BEAT_MS)
          resetBeats();
      }
    }
    else
    {
      armed = true;
    }

    if (touch)
    {
      accIr += ir;
      accRed += red;
      if (++accN >= SPO2_DECIM)
      {
        irRing[ringPos] = accIr / accN;
        redRing[ringPos] = accRed / accN;
        ringPos = (ringPos + 1) % SPO2_LEN;
        accIr = 0;
        accRed = 0;
        accN = 0;
        if (ringFilled < SPO2_LEN)
          ringFilled++;
        if (sinceCalc < 255)
          sinceCalc++;
        if (fingerOn && ringFilled >= SPO2_LEN && sinceCalc >= SPO2_STEP)
        {
          sinceCalc = 0;
          calcSpo2(t);
        }
      }
    }
    if (spo2Val && t - lastSpo2T > SPO2_HOLD_MS)
    {
      spo2Val = 0;
      spo2HistN = 0;
      spo2HistPos = 0;
    }

    if (fingerOn && !settling && height > 0)
    {
      float snr = noise > 0 ? height / noise : 0;
      float q = clampf((snr - SNR_MIN) * 100.0f / (SNR_MIN * 5.0f), 0.0f, 100.0f);
      qualSmooth += (q - qualSmooth) * 0.02f;
    }
    else if (!fingerOn)
    {
      qualSmooth = 0;
    }

    pubBeatBpm = (int)(smoothBpm + 0.5f);

    // the shown BPM: appears after a few beats, then changes smoothly
    if (smoothBpm <= 0)
    {
      shownBpm = 0;
      jumpRef = 0;
    }
    else if (shownBpm <= 0)
    {
      if (ivCount >= IV_NEEDED && lastTwoAgree())
      {
        shownBpm = smoothBpm;
        lastAgreeT = t;
        jumpRef = 0;
      }
    }
    else
    {
      if (fabsf(smoothBpm - shownBpm) <= JUMP_TOL * shownBpm)
      {
        float step = BPM_MAX_SLEW / PULSE_HZ;
        shownBpm += clampf(smoothBpm - shownBpm, -step, step);
        lastAgreeT = t;
        jumpRef = 0;
      }
      else
      {
        if (jumpRef <= 0 || fabsf(smoothBpm - jumpRef) > 0.10f * jumpRef)
        {
          jumpRef = smoothBpm;
          jumpSince = t;
        }
        if (t - jumpSince >= JUMP_CONFIRM_MS)
        {
          shownBpm = smoothBpm;
          lastAgreeT = t;
          jumpRef = 0;
        }
      }
      if (t - lastAgreeT > HOLD_MS)
      {
        shownBpm = 0;
        jumpRef = 0;
      }
    }

    pubBpm = (int)(shownBpm + 0.5f);
    pubCount = ivCount;
    pubTouch = touch;
    pubFinger = fingerOn;
    pubSettling = settling;
    pubSpo2 = fingerOn ? spo2Val : 0;
    pubQuality = (uint8_t)(qualSmooth + 0.5f);
    prevWave = wave;
    prevT = t;
    pubAmp = (uint16_t)clampf(height, 0.0f, 65000.0f);
  }
};

PulseDetector pulse;
volatile uint32_t beatFlashUntil = 0;

#if USE_MAX30102
MAX30105 particleSensor;
#endif
bool sensorOk = false;
SemaphoreHandle_t i2cLock = NULL;

// true when there is a BPM to show and send
bool bpmReady()
{
  return pulse.pubFinger && !pulse.pubSettling &&
         pulse.pubBpm >= READY_BPM_MIN && pulse.pubBpm <= READY_BPM_MAX;
}

// =====================================================
//  Sensor task
// =====================================================
#if USE_MAX30102
void sensorTask(void *arg)
{
  TickType_t lastWake = xTaskGetTickCount();
  uint32_t irS[16], redS[16];

  for (;;)
  {
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(5));
    if (!sensorOk)
      continue;

    uint8_t cnt = 0;
    if (xSemaphoreTake(i2cLock, pdMS_TO_TICKS(100)) == pdTRUE)
    {
      particleSensor.check();
      while (particleSensor.available() && cnt < 16)
      {
        redS[cnt] = particleSensor.getFIFORed();
        irS[cnt] = particleSensor.getFIFOIR();
        cnt++;
        particleSensor.nextSample();
      }
      xSemaphoreGive(i2cLock);
    }

    uint32_t now = millis();
    for (uint8_t k = 0; k < cnt; k++)
    {
      uint32_t t = now - (uint32_t)(cnt - 1 - k) * SENSOR_MS;
      pulse.update(irS[k], redS[k], t);

      if (pulse.beatFlag)
      {
        pulse.beatFlag = false;
        beatFlashUntil = t + 120;
      }
    }
  }
}
#else
void sensorTask(void *arg)
{
  const uint16_t readsPerSample = 2 * SENSOR_MS;
  TickType_t lastWake = xTaskGetTickCount();
  uint32_t acc = 0;
  uint16_t cnt = 0;

  for (;;)
  {
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(1));

    if ((TickType_t)(xTaskGetTickCount() - lastWake) > pdMS_TO_TICKS(3))
    {
      lastWake = xTaskGetTickCount();
      acc = 0;
      cnt = 0;
      continue;
    }

    if (!sensorOk)
    {
      acc = 0;
      cnt = 0;
      continue;
    }

    acc += analogRead(PIN_PULSE);
    acc += analogRead(PIN_PULSE);
    cnt += 2;

    if (cnt >= readsPerSample)
    {
      uint32_t t = millis();
      pulse.update(acc / cnt, 0, t);
      acc = 0;
      cnt = 0;

      if (pulse.beatFlag)
      {
        pulse.beatFlag = false;
        beatFlashUntil = t + 120;
      }
    }
  }
}
#endif

// =====================================================
//  Session stats
// =====================================================
uint32_t statSum = 0;
uint16_t statCount = 0;
int statMin = 0;
int statMax = 0;

void statsService()
{
  static uint32_t lastTick = 0;
  static uint32_t lostSince = 0;
  uint32_t now = millis();

  if (bpmReady())
  {
    lostSince = 0;
    if (now - lastTick >= 1000)
    {
      lastTick = now;
      int b = pulse.pubBpm;
      if (statCount == 0)
      {
        statMin = b;
        statMax = b;
      }
      if (b < statMin)
        statMin = b;
      if (b > statMax)
        statMax = b;
      statSum += b;
      if (statCount < 65000)
        statCount++;
    }
  }
  else
  {
    if (!lostSince)
      lostSince = now;
    if (now - lostSince > 5000)
    {
      statSum = 0;
      statCount = 0;
    }
  }
}

// =====================================================
//  Alert (red LED + buzzer)
// =====================================================
bool alertOn = false;
uint32_t outSince = 0;

void buzzerSet(bool on)
{
  static bool state = false;
  if (on == state)
    return;
  state = on;
  if (on)
    tone(PIN_BUZZER, BUZZER_FREQ);
  else
    noTone(PIN_BUZZER);
}

void alertService()
{
  if (!bpmReady())
  {
    alertOn = false;
    outSince = 0;
    digitalWrite(PIN_LED_R, LOW);
    buzzerSet(false);
    return;
  }

  int bpm = pulse.pubBpm;

  if (!alertOn)
  {
    if (bpm < BPM_LOW || bpm > BPM_HIGH)
    {
      if (!outSince)
        outSince = millis();
      if (millis() - outSince >= ALERT_ON_MS)
        alertOn = true;
    }
    else
    {
      outSince = 0;
    }
  }
  else if (bpm >= BPM_LOW + ALERT_HYST && bpm <= BPM_HIGH - ALERT_HYST)
  {
    alertOn = false;
    outSince = 0;
  }

  if (alertOn)
  {
    digitalWrite(PIN_LED_R, HIGH);
    buzzerSet((millis() / 250) % 2 == 0);
  }
  else
  {
    digitalWrite(PIN_LED_R, LOW);
    buzzerSet(false);
  }
}

// =====================================================
//  Page button
// =====================================================
#define NUM_PAGES 8
uint8_t page = 0;

void pageButtonService()
{
  static uint32_t downSince = 0;
  static bool fired = false;

  if (digitalRead(PIN_PAGE) != LOW)
  {
    downSince = 0;
    fired = false;
    return;
  }
  if (!downSince)
    downSince = millis();
  if (!fired && millis() - downSince >= DEBOUNCE_MS)
  {
    fired = true;
    page = (page + 1) % NUM_PAGES;
  }
}

// =====================================================
//  Screen
// =====================================================
void oledFlush()
{
  if (i2cLock && xSemaphoreTake(i2cLock, pdMS_TO_TICKS(200)) == pdTRUE)
  {
    display.display();
    xSemaphoreGive(i2cLock);
  }
}

void drawId()
{
  display.drawFastHLine(0, 54, 128, SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 56);
  display.print("ID ");
  display.print(DEVICE_ID);
  display.print("  CH ");
  display.print(channel); // WiFi / ESP-NOW channel (the receiver must use the same one)
}

void showMsg(const char *a, const char *b = "", const char *c = "")
{
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println(a);
  display.setCursor(0, 20);
  display.println(b);
  display.setCursor(0, 40);
  display.println(c);
  drawId();
  oledFlush();
}

void drawSecond()
{
  display.drawFastHLine(0, 35, 128, SSD1306_WHITE);

  bool ok = bpmReady();
  char buf[24];
  char buf2[24] = "";
  uint8_t size = 2;

  switch (page)
  {
  case 0:
#if !USE_MAX30102
    snprintf(buf, sizeof(buf), "SpO2 n/a");
#else
    if (pulse.pubFinger && pulse.pubSpo2 > 0)
      snprintf(buf, sizeof(buf), "SpO2 %d%%", (int)pulse.pubSpo2);
    else
      snprintf(buf, sizeof(buf), "SpO2 --");
#endif
    break;

  case 1:
    if (ok && pulse.pubRhythm == 1)
      snprintf(buf, sizeof(buf), "Regular");
    else if (ok && pulse.pubRhythm == 2)
      snprintf(buf, sizeof(buf), "Irregular");
    else
      snprintf(buf, sizeof(buf), "Rhythm --");
    break;

  case 2:
    if (ok && pulse.pubRmssd > 0)
      snprintf(buf, sizeof(buf), "HRV %dms", (int)(pulse.pubRmssd + 0.5f));
    else
      snprintf(buf, sizeof(buf), "HRV --");
    break;

  case 3:
    if (ok && pulse.pubLastIv > 0)
      snprintf(buf, sizeof(buf), "Beat %dms", (int)pulse.pubLastIv);
    else
      snprintf(buf, sizeof(buf), "Beat --");
    break;

  case 4:
    if (pulse.pubFinger)
      snprintf(buf, sizeof(buf), "Qual %d%%", (int)pulse.pubQuality);
    else
      snprintf(buf, sizeof(buf), "Qual --");
    break;

  case 5:
    size = 1;
#if USE_MAX30102
    snprintf(buf, sizeof(buf), "IR  %lu", (unsigned long)pulse.pubIr);
    snprintf(buf2, sizeof(buf2), "RED %lu", (unsigned long)pulse.pubRed);
#else
    snprintf(buf, sizeof(buf), "ADC %lu  (0-4095)", (unsigned long)pulse.pubIr);
    snprintf(buf2, sizeof(buf2), "pulse size %u", (unsigned)pulse.pubAmp);
#endif
    break;

  default:
    size = 1;
    if (statCount > 0)
    {
      snprintf(buf, sizeof(buf), "min %d  avg %d", statMin, (int)(statSum / statCount));
      snprintf(buf2, sizeof(buf2), "max %d  (%us)", statMax, (unsigned)statCount);
    }
    else
    {
      snprintf(buf, sizeof(buf), "no data yet");
    }
    break;
  }

  display.setTextSize(size);
  display.setCursor(0, 38);
  display.print(buf);
  if (buf2[0])
  {
    display.setCursor(0, 46);
    display.print(buf2);
  }
}

// page 8: graph of the time between beats (the rhythm)
// a regular rhythm is a flat line, an irregular one jumps up and down
#define GRAPH_PAGE 7
void drawGraphPage()
{
  const int px = 27, py = 11, pw = 101, ph = 42; // plot box

  display.drawRect(px - 1, py - 1, pw + 2, ph + 2, SSD1306_WHITE);
  display.setTextSize(1);

  uint8_t n = pulse.pubIvHistN;
  uint8_t pos = pulse.pubIvHistPos;
  if (n > IV_HIST)
    n = IV_HIST;

  if (!pulse.pubFinger || n < 3)
  {
    display.setCursor(px + 12, py + 17);
    display.print(pulse.pubFinger ? "Measuring..." : "Place finger");
    return;
  }

  uint16_t v[IV_HIST];
  for (uint8_t i = 0; i < n; i++)
    v[i] = pulse.pubIvHist[(pos + IV_HIST - n + i) % IV_HIST]; // oldest first

  uint16_t lo = v[0], hi = v[0];
  uint32_t sum = 0;
  for (uint8_t i = 0; i < n; i++)
  {
    if (v[i] < lo)
      lo = v[i];
    if (v[i] > hi)
      hi = v[i];
    sum += v[i];
  }
  if (hi - lo < 100)
  { // keep a minimum scale so a steady rhythm looks flat, not noisy
    uint16_t mid = (hi + lo) / 2;
    lo = mid > 50 ? mid - 50 : 0;
    hi = lo + 100;
  }
  float mean = sum / (float)n;

  // scale labels (milliseconds between beats)
  display.setCursor(0, py);
  display.print((int)hi);
  display.setCursor(0, py + ph / 2 - 4);
  display.print("ms");
  display.setCursor(0, py + ph - 8);
  display.print((int)lo);

  // dotted line = average
  int ym = py + ph - 1 - (int)((mean - lo) * (ph - 1) / (float)(hi - lo));
  for (int x = px; x < px + pw; x += 4)
    display.drawPixel(x, ym, SSD1306_WHITE);

  // the beat gaps, newest on the right
  float step = (pw - 1) / (float)(IV_HIST - 1);
  int prevX = 0, prevY = 0;
  for (uint8_t i = 0; i < n; i++)
  {
    int x = px + pw - 1 - (int)((n - 1 - i) * step + 0.5f);
    int y = py + ph - 1 - (int)((v[i] - lo) * (ph - 1) / (float)(hi - lo));
    if (y < py)
      y = py;
    if (y > py + ph - 1)
      y = py + ph - 1;
    if (i > 0)
      display.drawLine(prevX, prevY, x, y, SSD1306_WHITE);
    display.fillRect(x - 1, y - 1, 3, 3, SSD1306_WHITE);
    prevX = x;
    prevY = y;
  }
}

void drawScreen()
{
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print(paired ? "RX:OK" : "RX:--");
  display.setCursor(42, 0);
  display.print(siteOk ? "Web:OK" : (wifiOk ? "WiFi:OK" : "WiFi:--"));
  char pg[8];
  snprintf(pg, sizeof(pg), "%d/%d", page + 1, NUM_PAGES);
  display.setCursor(104, 0);
  display.print(pg);

  if (page == GRAPH_PAGE)
  {
    drawGraphPage();
    drawId();
    oledFlush();
    return;
  }

  if (bpmReady())
  {
    display.setTextSize(3);
    display.setCursor(0, 11);
    display.print(pulse.pubBpm);
    display.setTextSize(2);
    display.setCursor(60, 17);
    display.print("BPM");

    if (alertOn)
    {
      display.setTextSize(1);
      display.setCursor(100, 24);
      display.print(pulse.pubBpm < BPM_LOW ? "LOW" : "HIGH");
    }
  }
  else
  {
    display.setTextSize(1);
    display.setCursor(0, 13);

    if (!sensorOk)
    {
      display.print("Sensor not found");
      display.setCursor(0, 25);
      display.print("check the wires");
    }
    else if (!pulse.pubTouch)
    {
#if USE_MAX30102
      display.print("Place finger on");
      display.setCursor(0, 25);
      display.print("the sensor");
#else
      display.print("No sensor signal");
      display.setCursor(0, 25);
      display.print("check S = GPIO3");
#endif
    }
    else if (pulse.pubSaturated)
    {
      display.print("Press lighter");
    }
    else if (!pulse.pubFinger || pulse.pubSettling)
    {
      display.print("Place finger...");
    }
    else
    {
      display.print("Measuring...");
    }
  }

  if (millis() < beatFlashUntil)
    display.fillCircle(118, 17, 3, SSD1306_WHITE);

  drawSecond();
  drawId();

  oledFlush();
}

// =====================================================
//  Power button (deep sleep)
// =====================================================
bool btnDown()
{
  return digitalRead(PIN_BTN) == LOW;
}

void waitRelease()
{
  uint32_t start = millis();
  uint32_t upSince = 0;

  while (millis() - start < 5000)
  {
    if (btnDown())
    {
      upSince = 0;
    }
    else
    {
      if (!upSince)
        upSince = millis();
      if (millis() - upSince >= 50)
        return;
    }
    delay(5);
  }
}

void sleepNow()
{
  buzzerSet(false);
  pinMode(PIN_LED_R, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  gpio_hold_en((gpio_num_t)PIN_LED_R);
  gpio_hold_en((gpio_num_t)PIN_BUZZER);
  gpio_deep_sleep_hold_en();

  // ESP32-C3: wake up when the power button pulls GPIO4 to GND
  pinMode(PIN_BTN, INPUT_PULLUP);
  gpio_pulldown_dis((gpio_num_t)PIN_BTN);
  gpio_pullup_en((gpio_num_t)PIN_BTN);
  esp_deep_sleep_enable_gpio_wakeup(1ULL << PIN_BTN, ESP_GPIO_WAKEUP_GPIO_LOW);

  esp_deep_sleep_start();
}

void powerOff()
{
  sensorOk = false;
  showMsg("Turning off...", "click to turn on");
  delay(600);
  waitRelease();

  display.clearDisplay();
  oledFlush();
  if (i2cLock && xSemaphoreTake(i2cLock, pdMS_TO_TICKS(200)) == pdTRUE)
  {
#if USE_MAX30102
    particleSensor.shutDown();
#endif
    display.ssd1306_command(SSD1306_DISPLAYOFF);
    xSemaphoreGive(i2cLock);
  }
  delay(100);
  sleepNow();
}

void powerButtonService()
{
  static uint32_t downSince = 0;

  if (!btnDown())
  {
    downSince = 0;
    return;
  }
  if (!downSince)
    downSince = millis();
  if (millis() - downSince >= DEBOUNCE_MS)
    powerOff();
}

void powerOnCheck()
{
  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)PIN_LED_R);
  gpio_hold_dis((gpio_num_t)PIN_BUZZER);
  pinMode(PIN_BTN, INPUT_PULLUP);

  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO)
  {
    uint32_t t = millis();
    while (btnDown() && millis() - t < DEBOUNCE_MS)
      delay(2);
    if (millis() - t < DEBOUNCE_MS)
      sleepNow();
  }

  waitRelease();
}

// =====================================================
//  WiFi
//
//  WiFi and ESP-NOW use ONE radio, so they must be on the SAME channel.
//  When the sender is connected to the router, that channel is the router's channel.
//  The sender remembers it (routerCh) and never hops away from it, so the link to the
//  receiver and the upload to the website work at the same time.
// =====================================================
void wifiBegin()
{
  // with a known channel the search only looks there (short, does not disturb ESP-NOW)
  WiFi.begin(WIFI_SSID, WIFI_PASS, (int32_t)routerCh);
  // many C3 Super Mini boards only connect reliably with lower transmit power
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  wifiConnecting = true;
  wifiStart = millis();
  wifiLastTry = wifiStart;
}

void onWifiConnected()
{
  wifiOk = true;
  wifiConnecting = false;
  wifiFails = 0;
  routerCh = WiFi.channel();
  channel = routerCh; // ESP-NOW now runs on the router's channel
  Serial.printf("WiFi connected, radio channel = %u (the receiver must listen on this channel)\n", (unsigned)routerCh);
}

void wifiService()
{
  if (WiFi.status() == WL_CONNECTED)
  {
    if (!wifiOk)
      onWifiConnected();
    return;
  }

  wifiOk = false;

  if (wifiConnecting)
  {
    if (millis() - wifiStart > 10000)
    {
      WiFi.disconnect(false);
      wifiConnecting = false;
      if (++wifiFails >= 3)
        routerCh = 0; // maybe the router changed its channel: search every channel again
    }
    return;
  }

  // Channel known: retry often (it does not move the radio). Channel unknown: a full search
  // moves the radio and can break the receiver link, so it is done rarely when linked.
  uint32_t wait = routerCh ? 15000 : (paired ? 120000 : 30000);
  if (millis() - wifiLastTry > wait)
    wifiBegin();
}

// =====================================================
//  Website upload: every field flask_app.py accepts
//  (own task, so a slow website never delays the receiver link)
// =====================================================
void uploadTask(void *arg)
{
  WiFiClientSecure client;
  client.setInsecure(); // no certificate check, fine for a school project

  for (;;)
  {
    if (!wifiOk)
    {
      siteOk = false;
      client.stop();
      vTaskDelay(pdMS_TO_TICKS(300));
      continue;
    }

    uint32_t t0 = millis();
    bool ok = bpmReady();
    char body[256];
    snprintf(body, sizeof(body),
             "{\"id\":\"%s\",\"valid\":%d,\"bpm\":%d,\"hrv\":%d,\"ibi\":%d,\"quality\":%d,\"rhythm\":%d,\"spo2\":%d,\"alert\":%d}",
             DEVICE_ID, ok ? 1 : 0, ok ? (int)pulse.pubBpm : 0,
             ok ? (int)(pulse.pubRmssd + 0.5f) : 0, ok ? (int)pulse.pubLastIv : 0,
             pulse.pubFinger ? (int)pulse.pubQuality : 0, ok ? (int)pulse.pubRhythm : 0,
             pulse.pubFinger ? (int)pulse.pubSpo2 : 0, alertOn ? 1 : 0);

    HTTPClient http;
    http.setReuse(true);
    http.setConnectTimeout(5000);
    http.setTimeout(5000);
    int code = -1;
    String reply;
    if (http.begin(client, SITE_URL))
    {
      http.addHeader("Content-Type", "application/json");
      http.addHeader("X-Device-Key", DEVICE_KEY);
      code = http.POST((uint8_t *)body, strlen(body));
      reply = http.getString();
      http.end();
    }

    siteOk = (code == 200);
    static bool wasOk = false;
    if (siteOk && !wasOk)
      Serial.println("Website upload OK");
    wasOk = siteOk;

    if (!siteOk)
    {
      client.stop();
      Serial.printf("Website upload failed: %d (%s), WiFi signal %d dBm, free memory %u\n",
                    code, code < 0 ? HTTPClient::errorToString(code).c_str() : "the website answered, but not OK",
                    (int)WiFi.RSSI(), (unsigned)ESP.getFreeHeap());
      if (reply.length())
        Serial.println(reply.substring(0, 200));
      vTaskDelay(pdMS_TO_TICKS(2000));
    }
    else
    {
      uint32_t spent = millis() - t0;
      vTaskDelay(pdMS_TO_TICKS(spent < UPLOAD_MS ? UPLOAD_MS - spent : 20));
    }
  }
}

// =====================================================
//  ESP-NOW
// =====================================================
bool addPeer(const uint8_t *mac)
{
  if (esp_now_is_peer_exist(mac))
    return true;

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = 0; // 0 = use the channel the radio is on now
  peer.encrypt = false;
  peer.ifidx = WIFI_IF_STA;
  return esp_now_add_peer(&peer) == ESP_OK;
}

static void handleRx(const uint8_t *mac, const uint8_t *data, int len)
{
  if (len != sizeof(Packet))
    return;

  const Packet *p = (const Packet *)data;
  if (p->magic != MAGIC || p->type != PKT_ACK)
    return;

  memcpy(ackMac, mac, 6);
  lastAck = millis();
  gotAck = true;
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
  handleRx(info->src_addr, data, len);
}
#else
void onRecv(const uint8_t *mac, const uint8_t *data, int len)
{
  handleRx(mac, data, len);
}
#endif

void sendPacket(const uint8_t *mac, uint8_t type, uint8_t bpm, uint8_t valid, uint8_t rhythm = 0)
{
  Packet p = {MAGIC, type, bpm, valid, seqNo++, rhythm};
  esp_now_send(mac, (uint8_t *)&p, sizeof(p));
}

void linkService()
{
  if (gotAck)
  {
    gotAck = false;
    if (!paired || memcmp(ackMac, receiverMac, 6) != 0)
    {
      memcpy(receiverMac, ackMac, 6);
      addPeer(receiverMac);
      paired = true;
      Serial.printf("Receiver linked on channel %u\n", (unsigned)channel);
    }
  }

  if (paired && millis() - lastAck > 4000)
    paired = false;

  uint32_t now = millis();

  if (!paired)
  {
    if (now - lastBeacon >= 150)
    {
      sendPacket(BROADCAST_MAC, PKT_REQ, 0, 0);
      lastBeacon = now;
    }
    // Only hop channels while the router channel is still unknown.
    // Once it is known, stay on it so WiFi and ESP-NOW keep working together.
    if (!wifiOk && !wifiConnecting && routerCh == 0 && now - lastHop >= 450)
    {
      channel = channel % 13 + 1;
      esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
      lastHop = now;
    }
  }
  else if (now - lastSend >= 500)
  {
    bool valid = bpmReady();
    sendPacket(receiverMac, PKT_DATA, valid ? (uint8_t)pulse.pubBpm : 0, valid, valid ? pulse.pubRhythm : 0);
    lastSend = now;
  }
}

// =====================================================
//  setup and loop
// =====================================================
void setup()
{
  powerOnCheck();
  Serial.begin(115200);

  pinMode(PIN_LED_R, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  pinMode(PIN_PAGE, INPUT_PULLUP);

  i2cLock = xSemaphoreCreateMutex();

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);

  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C))
    Serial.println("OLED not found");
  showMsg("Sender starting...");

#if USE_MAX30102
  if (particleSensor.begin(Wire, I2C_SPEED_FAST))
  {
    particleSensor.setup(SENSOR_BRIGHTNESS, 4, 2, 200, 411, 4096);
    sensorOk = true;
    Serial.println("MAX30102 found");
    xTaskCreatePinnedToCore(sensorTask, "pulse", 10240, NULL, 5, NULL, SENSOR_CORE);
  }
  else
  {
    Serial.println("MAX30102 not found, check SDA / SCL / 3V3 / GND");
    showMsg("MAX30102 not found", "check the wires");
    delay(1500);
  }
#else
  pinMode(PIN_PULSE, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_PULSE, ADC_11db);
  sensorOk = true;
  xTaskCreatePinnedToCore(sensorTask, "pulse", 4096, NULL, 5, NULL, SENSOR_CORE);
#endif

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // needed: with WiFi sleep on, ESP-NOW packets get lost
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);

  showMsg("Searching WiFi:", WIFI_SSID, "please wait...");
  wifiBegin();
  while (millis() - wifiStart < 8000 && WiFi.status() != WL_CONNECTED)
  {
    delay(100);
    powerButtonService();
  }

  if (WiFi.status() == WL_CONNECTED)
  {
    onWifiConnected();
    Serial.print("ESP32 IP address: ");
    Serial.println(WiFi.localIP());
    showMsg("WiFi connected", WIFI_SSID, WiFi.localIP().toString().c_str());
  }
  else
  {
    WiFi.disconnect(false);
    wifiConnecting = false;
    showMsg("WiFi not found", "continuing with", "ESP-NOW only");
  }
  delay(800);

  if (esp_now_init() != ESP_OK)
  {
    showMsg("ESP-NOW failed");
    delay(2000);
    ESP.restart();
  }
  esp_now_register_recv_cb(onRecv);
  addPeer(BROADCAST_MAC);
  if (!wifiOk)
    esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);

  // the C3 has one core: the upload task has low priority, the sensor task has high priority
  xTaskCreatePinnedToCore(uploadTask, "upload", 16384, NULL, 1, NULL, 0);

  Serial.print("Sender MAC: ");
  Serial.println(WiFi.macAddress());
}

void loop()
{
  static uint32_t lastIpPrint = 0;
  if (wifiOk && millis() - lastIpPrint >= 5000)
  {
    lastIpPrint = millis();
    Serial.print("ESP32 IP address: ");
    Serial.println(WiFi.localIP());
    Serial.printf("channel %u, receiver %s, website %s\n",
                  (unsigned)channel, paired ? "linked" : "NOT linked", siteOk ? "OK" : "NOT OK");
  }
  static uint32_t lastNoWifi = 0;
  if (!wifiOk && millis() - lastNoWifi >= 5000)
  {
    lastNoWifi = millis();
    Serial.printf("No WiFi (status %d): check the name, the password and that it is 2.4 GHz.\n", (int)WiFi.status());
  }

  static uint32_t lastDbg = 0;
  if (millis() - lastDbg >= 1000)
  {
    lastDbg = millis();
    Serial.printf("raw=%lu amp=%u shown=%d beatBpm=%d gaps=%u lastGap=%ums quality=%u finger=%d ready=%d\n",
                  (unsigned long)pulse.pubIr, (unsigned)pulse.pubAmp, (int)pulse.pubBpm, (int)pulse.pubBeatBpm,
                  (unsigned)pulse.pubCount, (unsigned)pulse.pubLastIv,
                  (unsigned)pulse.pubQuality, (int)pulse.pubFinger, (int)bpmReady());
  }

  powerButtonService();
  pageButtonService();
  statsService();
  wifiService();
  linkService();
  alertService();

  if (millis() - lastDraw >= 250)
  {
    drawScreen();
    lastDraw = millis();
  }

  delay(2); // one core only: give the other tasks time to run
}
