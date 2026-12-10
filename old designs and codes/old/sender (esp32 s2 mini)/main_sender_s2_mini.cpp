/*
  Heart rate bracelet - sender side
  Board: ESP32-S2 mini, MAX30102 heart rate + SpO2 sensor (I2C), SSD1306 OLED

  What it does:
   - reads the MAX30102 (red + infrared light) and works out: heart rate (BPM),
     SpO2 (oxygen in the blood), heart rhythm (regular / irregular), HRV,
     beat interval and signal quality
   - the OLED always shows the HEART RATE on top and ONE more value below it
     (the bottom line always shows the website ID number)
   - the page button (GPIO14) changes which value is shown below the heart rate
   - tries to join the WiFi called "uu"
   - while on WiFi, sends BPM, SpO2, rhythm, HRV, beat gap and quality to the website every 3 s
     (top line of the screen shows Web:OK when the website accepts the data)
   - looks for the receiver bracelet and sends it the BPM over ESP-NOW
   - if the BPM is under 55 or over 120 the red LED lights up and the buzzer beeps

  Wiring:
   MAX30102: VIN = 3V3, GND = GND, SDA = GPIO8, SCL = GPIO9  (INT is not used)
   OLED:     VDD = 3V3, GND = GND, SDA = GPIO8, SCK = GPIO9  (same two wires as the MAX30102)
   Passive buzzer + = GPIO1, - = GND
   Red LED + = GPIO2, LED - -> resistor -> GND
   Power button = GPIO4 to GND (press once = off, press again = on)
   Page button  = GPIO14 to GND (changes the second value on the screen)
   Battery: LiPo -> TP4056, TP4056 OUT+ -> VBUS (5V pin), OUT- -> GND
   (GPIO3 is not used any more, the old analog pulse sensor is gone)

  Libraries: Adafruit GFX, Adafruit SSD1306, SparkFun MAX3010x
  PlatformIO board: lolin_s2_mini

  Note: this is a school project sensor, the values are NOT medical measurements.
*/

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <freertos/semphr.h>
#include <MAX30105.h>         // MAX30102 driver (the SparkFun library calls it MAX30105)
#include "spo2_algorithm.h" // SpO2 maths from the same library (keep this include LAST)

// pins
#define PIN_SDA 8
#define PIN_SCL 9
#define PIN_BUZZER 1
#define PIN_LED_R 2
#define PIN_BTN 4   // power button, must be an RTC pin (GPIO0-21 on the S2) so it can wake from deep sleep
#define PIN_PAGE 14 // page button (second value on the screen)

// alert settings
#define BPM_LOW 55       // under this = alert
#define BPM_HIGH 120     // over this = alert
#define ALERT_ON_MS 2000 // must stay out of range for 2 s before we alert (no false alarms)
#define ALERT_HYST 2     // must come back 2 BPM inside the range before the alert stops
#define BUZZER_FREQ 2500 // passive buzzer tone in Hz

#define DEBOUNCE_MS 40 // button must be held this long to count as a press

// wifi
const char *WIFI_SSID = "uu";
const char *WIFI_PASS = "12345678";

// website: the code (ID) is 4 numbers, the key is a secret password shared with the website
const char *SITE_URL = "https://uu3mk.pythonanywhere.com/api/data";
const char *DEVICE_ID = "1111"; // the 4-number code of this device
const char *DEVICE_KEY = "k7Q2xM9pTz4Wn8Rb"; // secret password, must be the SAME in flask_app.py
#define UPLOAD_MS 500 // send to the website every half a second
volatile bool siteOk = false; // true when the last upload worked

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
  uint8_t valid; // 1 = finger is on the sensor and the BPM is real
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

static inline float clampf(float v, float lo, float hi)
{
  return v < lo ? lo : (v > hi ? hi : v);
}

// =====================================================
//  Heart rate + SpO2 from the MAX30102
// =====================================================
// ---- detector start (heart rate, HRV, rhythm and SpO2 maths) ----
#define SENSOR_BRIGHTNESS 60 // LED power 0-255 (60 is good for a finger)
#define SENSOR_SPS 50        // samples per second we get from the sensor (200 sps, averaged by 4)
#define SENSOR_MS (1000 / SENSOR_SPS)

#define PULSE_INVERT 1 // 1 = a heartbeat makes the IR number go DOWN (normal for the MAX30102). Set to 0 if BPM looks wrong.
#define FINGER_ON_IR 50000  // IR number above this = something touches the sensor
#define FINGER_OFF_IR 30000 // IR number under this = finger is gone
#define SAT_IR 250000       // IR number this high = sensor is "full" (pressing too hard)

#define PULSE_HZ SENSOR_SPS      // samples per second
#define PULSE_WIN (3 * PULSE_HZ) // look at the last 3 seconds
#define LP_N 2                   // smoothing over 2 samples
#define MIN_AMP 60               // smaller pulse than this (IR counts) = no pulse
#define MAX_AMP 30000            // bigger than this = movement, not a pulse
#define SNR_MIN 5                // pulse must be 5x bigger than the noise
#define SETTLE_MS 2000           // ignore beats for 2 s after the finger lands
#define REFRACT_MIN 280          // two beats can't be closer than this (ms)
#define NO_BEAT_MS 3500          // no beat for 3.5 s = forget the BPM
#define IV_MIN_MS 285            // shortest believable gap between beats
#define IV_MAX_MS 1700           // longest believable gap between beats
#define IV_KEEP 8                // how many gaps we remember
#define IV_NEEDED 4              // gaps needed before showing a BPM
#define IV_TOLERANCE 0.30f       // a gap 30% off the median gets rejected
#define BPM_SMOOTH 0.35f         // lower = steadier number, higher = faster reaction
#define HRV_KEEP 20              // how many gaps we use for HRV
#define HRV_NEEDED 6             // gaps needed before showing HRV
#define RHYTHM_IRREG 0.20f       // beat gaps jumping around more than 20% = "irregular" rhythm (rough guess)

#define SPO2_LEN 100              // SpO2 maths looks at 100 samples = 4 seconds at 25 per second
#define SPO2_STEP 25              // and works out a new SpO2 every 25 new samples = every second
#define SPO2_DECIM (SENSOR_SPS / 25)
#define SPO2_MIN_OK 80            // under this the number is not believable
#define SPO2_HOLD_MS 8000         // no good SpO2 for 8 s = forget it

struct PulseDetector
{
  // results the rest of the program reads
  volatile int pubBpm = 0;
  volatile uint8_t pubCount = 0;
  volatile bool pubTouch = false;     // something touches the sensor
  volatile bool pubFinger = false;    // finger on and the pulse signal is good
  volatile bool pubSettling = false;
  volatile bool pubSaturated = false; // sensor is full (press lighter)
  volatile bool beatFlag = false;

  uint8_t pubSpo2 = 0;    // SpO2 in % (0 = not known)
  uint8_t pubQuality = 0; // signal quality 0-100
  uint16_t pubLastIv = 0; // last beat-to-beat gap in ms (0 = not known)
  float pubRmssd = 0;     // HRV in ms (0 = not known)
  uint8_t pubRhythm = 0;  // heart rhythm: 0 = not known, 1 = regular, 2 = irregular
  uint32_t pubIr = 0;     // latest raw IR value
  uint32_t pubRed = 0;    // latest raw RED value
  uint16_t pubAmp = 0;    // size of the pulse wave

  // internal stuff
  uint32_t n = 0;
  uint32_t lastBeatT = 0;
  uint32_t fingerT = 0;
  uint32_t sinceClear = 0;
  int32_t ma[LP_N] = {};
  uint8_t maIdx = 0;
  int32_t maSum = 0;
  float base = 0, hi = 0, lo = 0, noise = 0, s1 = 0, s2 = 0;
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
  uint16_t hrv[HRV_KEEP] = {};
  uint8_t hrvCount = 0;
  float qualSmooth = 0;
  float prevWave = 0; // previous sample, used to find the exact beat time
  uint32_t prevT = 0;

  // SpO2 stuff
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
    hrvCount = 0;
    pubRmssd = 0;
    pubRhythm = 0;
    pubLastIv = 0;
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

  // median of the stored beat gaps
  float medianIv()
  {
    if (ivCount == 0)
      return 0;

    uint16_t tmp[IV_KEEP];
    for (uint8_t i = 0; i < ivCount; i++)
      tmp[i] = iv[i];

    // small insertion sort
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

  // remember the gap (in order) and work out HRV (RMSSD)
  void pushHrv(uint32_t ms)
  {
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

    if (hrvCount >= HRV_NEEDED)
    {
      float sum = 0;
      for (uint8_t i = 1; i < hrvCount; i++)
      {
        float d = (float)hrv[i] - (float)hrv[i - 1];
        sum += d * d;
      }
      pubRmssd = sqrtf(sum / (hrvCount - 1));

      // rhythm: are the gaps between beats about the same size?
      float total = 0;
      for (uint8_t i = 0; i < hrvCount; i++)
        total += hrv[i];
      float meanIv = total / hrvCount;
      pubRhythm = (pubRmssd / meanIv > RHYTHM_IRREG) ? 2 : 1;
    }
    else
    {
      pubRmssd = 0;
      pubRhythm = 0;
    }
  }

  // add a new gap between two beats (in ms) and update the BPM
  void addInterval(uint32_t ms)
  {
    if (ms < IV_MIN_MS || ms > IV_MAX_MS)
      return; // not a real heartbeat gap

    if (ivCount >= 3)
    {
      float med = medianIv();
      // skip one odd gap (missed or double-counted beat),
      // but if it keeps happening the heart rate really changed, so accept it
      if (fabsf((float)ms - med) > med * IV_TOLERANCE)
      {
        if (++rejects < 3)
          return;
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
    pushHrv(ms);

    // average only the gaps close to the median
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

    if (smoothBpm <= 0)
      smoothBpm = bpm;
    else
      smoothBpm += (bpm - smoothBpm) * BPM_SMOOTH;
  }

  // work out SpO2 from the last 4 seconds (the maths is from the SparkFun library)
  void calcSpo2(uint32_t t)
  {
    static uint32_t irBuf[SPO2_LEN];
    static uint32_t redBuf[SPO2_LEN];
    for (int i = 0; i < SPO2_LEN; i++)
    {
      int idx = (ringPos + i) % SPO2_LEN; // oldest sample first
      irBuf[i] = irRing[idx];
      redBuf[i] = redRing[idx];
    }

    int32_t spo2 = 0, hr = 0;
    int8_t spo2Ok = 0, hrOk = 0;
    maxim_heart_rate_and_oxygen_saturation(irBuf, SPO2_LEN, redBuf, &spo2, &spo2Ok, &hr, &hrOk);

    if (!spo2Ok || spo2 < SPO2_MIN_OK || spo2 > 100)
      return; // this try was not good, keep the old value

    spo2Hist[spo2HistPos] = (uint8_t)spo2;
    spo2HistPos = (spo2HistPos + 1) % 5;
    if (spo2HistN < 5)
      spo2HistN++;

    // use the middle value of the last 5 tries (steadier number)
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
  }

  // feed one sample (IR and RED values from the MAX30102) together with the time (ms) it was taken
  void update(uint32_t ir, uint32_t red, uint32_t t)
  {
    int32_t x = (int32_t)ir;
    n++;
    pubIr = ir;
    pubRed = red;
    pubSaturated = (ir >= SAT_IR);

    // first sample: fill all the filters with it
    if (!started)
    {
      for (int i = 0; i < LP_N; i++)
        ma[i] = x;
      maSum = LP_N * x;
      base = s1 = s2 = (float)x;
      started = true;
      clearWindow();
    }

    // smooth the signal
    maSum += x - ma[maIdx];
    ma[maIdx] = x;
    maIdx = (maIdx + 1) % LP_N;
    float s = maSum / (float)LP_N;

    // is something (a finger) touching the sensor? Easy to start, harder to lose.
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
      // finger just landed or left: start the filters again at the new level
      base = s1 = s2 = s;
      noise = 0;
      clearWindow();
      resetBeats();
      resetSpo2();
      fingerOn = false;
      offCount = 0;
      armed = true;
      qualSmooth = 0;
    }

    // baseline follows fast while searching for a good pulse, slow once we have one
    float follow = fingerOn ? (1.0f / (0.6f * PULSE_HZ)) : (1.0f / (0.4f * PULSE_HZ));
    base += (s - base) * follow;

    // noise level (the second difference ignores the slow pulse wave)
    noise += (fabsf(s - 2 * s1 + s2) - noise) * (1.0f / PULSE_HZ);
    s2 = s1;
    s1 = s;

    // the pulse wave: a beat should go UP
#if PULSE_INVERT
    float wave = base - s;
#else
    float wave = s - base;
#endif

    // keep the last 3 seconds and find the highest and lowest point
    win[winIdx] = wave;
    winIdx = (winIdx + 1) % PULSE_WIN;
    if (sinceClear < 100000)
      sinceClear++;

    if (n % 3 == 0)
    { // ~17 times per second is enough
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
    float height = hi - lo; // how big the pulse is

    // is the pulse signal good? Easy to start, harder to lose (so it doesn't flicker)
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
      { // bad signal for a whole second
        fingerOn = false;
        resetBeats();
      }
    }

    // a beat = the wave rising past upperLine, then we wait for it to drop under lowerLine
    float upperLine = lo + 0.65f * height;
    float lowerLine = lo + 0.35f * height;

    bool settling = fingerOn && (t - fingerT < SETTLE_MS);

    if (fingerOn)
    {
      if (settling)
      {
        // finger just landed, let the signal calm down first
        armed = (wave < lowerLine);
        lastBeatT = 0;
      }
      else
      {
        // the "too soon for another beat" time follows the heart rate
        uint32_t refractory = REFRACT_MIN;
        if (ivCount >= 3)
        {
          uint32_t fromMedian = (uint32_t)(medianIv() * 0.6f);
          if (fromMedian > refractory)
            refractory = fromMedian;
        }

        if (armed && wave > upperLine && (lastBeatT == 0 || t - lastBeatT > refractory))
        {
          armed = false;
          // time the wave really crossed the line: somewhere between the previous sample and this one
          uint32_t tb = t;
          float dw = wave - prevWave;
          if (t > prevT && dw > 0 && prevWave < upperLine)
            tb = prevT + (uint32_t)((upperLine - prevWave) / dw * (float)(t - prevT) + 0.5f);
          if (lastBeatT != 0 && tb > lastBeatT)
            addInterval(tb - lastBeatT);
          lastBeatT = tb;
          beatFlag = true;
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

    // SpO2: keep the last 4 seconds at 25 samples per second, and work out SpO2 every second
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

    // signal quality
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

    // publish the results
    pubBpm = (int)(smoothBpm + 0.5f);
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
// ---- detector end ----

PulseDetector pulse;
volatile uint32_t beatFlashUntil = 0;

MAX30105 particleSensor;
bool sensorOk = false;            // true when the MAX30102 answered
SemaphoreHandle_t i2cLock = NULL; // the OLED and the sensor share the same 2 wires, so they take turns

// true when we have a real BPM we can trust
bool bpmReady()
{
  return pulse.pubFinger && !pulse.pubSettling && pulse.pubCount >= IV_NEEDED && pulse.pubBpm > 0;
}

// =====================================================
//  Sensor reading: its own task, checks the sensor every 5 ms, every sample
//  gets its real time (the screen, WiFi and the website upload can not make it lose samples)
// =====================================================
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
      particleSensor.check(); // ask the sensor for new samples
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
      // the newest sample is "now", the older ones were taken SENSOR_MS earlier each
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

// =====================================================
//  Session stats (min / average / max BPM)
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
    // finger gone for 5 s = start a new session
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
    return; // nothing to change
  state = on;
  if (on)
    tone(PIN_BUZZER, BUZZER_FREQ);
  else
    noTone(PIN_BUZZER);
}

void alertService()
{
  // no finger or still measuring: everything off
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
    buzzerSet((millis() / 250) % 2 == 0); // beep on/off every 250 ms
  }
  else
  {
    digitalWrite(PIN_LED_R, LOW);
    buzzerSet(false);
  }
}

// =====================================================
//  Page button (changes the second value on the screen)
// =====================================================
#define NUM_PAGES 7
// 0 SpO2, 1 heart rhythm, 2 HRV, 3 beat gap, 4 signal quality, 5 raw IR + RED value, 6 BPM min/avg/max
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
    fired = true; // one press = one change
    page = (page + 1) % NUM_PAGES;
  }
}

// =====================================================
//  Screen
// =====================================================
// send the picture to the screen (the sensor must not talk at the same time)
void oledFlush()
{
  if (i2cLock && xSemaphoreTake(i2cLock, pdMS_TO_TICKS(200)) == pdTRUE)
  {
    display.display();
    xSemaphoreGive(i2cLock);
  }
}

// bottom line of the screen: the website ID number (always visible)
void drawId()
{
  display.drawFastHLine(0, 54, 128, SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 56);
  display.print("ID ");
  display.print(DEVICE_ID);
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

// the bottom part of the screen: the value chosen with the page button
void drawSecond()
{
  display.drawFastHLine(0, 35, 128, SSD1306_WHITE);

  bool ok = bpmReady();
  char buf[24];
  char buf2[24] = "";
  uint8_t size = 2;

  switch (page)
  {
  case 0: // SpO2 (oxygen in the blood)
    if (pulse.pubFinger && pulse.pubSpo2 > 0)
      snprintf(buf, sizeof(buf), "SpO2 %d%%", (int)pulse.pubSpo2);
    else
      snprintf(buf, sizeof(buf), "SpO2 --");
    break;

  case 1: // heart rhythm
    if (ok && pulse.pubRhythm == 1)
      snprintf(buf, sizeof(buf), "Regular");
    else if (ok && pulse.pubRhythm == 2)
      snprintf(buf, sizeof(buf), "Irregular");
    else
      snprintf(buf, sizeof(buf), "Rhythm --");
    break;

  case 2: // HRV
    if (ok && pulse.pubRmssd > 0)
      snprintf(buf, sizeof(buf), "HRV %dms", (int)(pulse.pubRmssd + 0.5f));
    else
      snprintf(buf, sizeof(buf), "HRV --");
    break;

  case 3: // gap between the last two beats
    if (ok && pulse.pubLastIv > 0)
      snprintf(buf, sizeof(buf), "Beat %dms", (int)pulse.pubLastIv);
    else
      snprintf(buf, sizeof(buf), "Beat --");
    break;

  case 4: // signal quality
    if (pulse.pubFinger)
      snprintf(buf, sizeof(buf), "Qual %d%%", (int)pulse.pubQuality);
    else
      snprintf(buf, sizeof(buf), "Qual --");
    break;

  case 5: // raw sensor values
    size = 1;
    snprintf(buf, sizeof(buf), "IR  %lu", (unsigned long)pulse.pubIr);
    snprintf(buf2, sizeof(buf2), "RED %lu", (unsigned long)pulse.pubRed);
    break;

  default: // 6: BPM min / avg / max of this measurement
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

void drawScreen()
{
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // top line: receiver link, wifi, page number
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print(paired ? "RX:OK" : "RX:--");
  display.setCursor(42, 0);
  display.print(siteOk ? "Web:OK" : (wifiOk ? "WiFi:OK" : "WiFi:--"));
  char pg[8];
  snprintf(pg, sizeof(pg), "%d/%d", page + 1, NUM_PAGES);
  display.setCursor(104, 0);
  display.print(pg);

  // heart rate area (always shown)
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
    // tell the user what is going on
    display.setTextSize(1);
    display.setCursor(0, 13);

    if (!sensorOk)
    {
      display.print("MAX30102 not found");
      display.setCursor(0, 25);
      display.print("check SDA/SCL/3V3");
    }
    else if (!pulse.pubTouch)
    {
      display.print("Place finger on");
      display.setCursor(0, 25);
      display.print("the sensor");
    }
    else if (pulse.pubSaturated)
    {
      display.print("Press lighter");
    }
    else if (!pulse.pubFinger || pulse.pubSettling)
    {
      display.print("Hold still...");
    }
    else
    {
      display.print("Measuring...");
    }
  }

  // little dot that blinks on every beat
  if (millis() < beatFlashUntil)
    display.fillCircle(118, 17, 3, SSD1306_WHITE);

  // second value (changes with the page button)
  drawSecond();
  drawId();

  oledFlush();
}

// =====================================================
//  Power button (press = off, press again = on)
//  "Off" is really deep sleep, the button wakes it up.
//  ESP32-S2: wake-up uses ext0 on an RTC pin (GPIO0-21).
// =====================================================
bool btnDown()
{
  return digitalRead(PIN_BTN) == LOW;
}

// wait until the button is let go (and stays let go)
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
  // make sure the LED and buzzer stay off while sleeping
  buzzerSet(false);
  pinMode(PIN_LED_R, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  gpio_hold_en((gpio_num_t)PIN_LED_R);
  gpio_hold_en((gpio_num_t)PIN_BUZZER);
  gpio_deep_sleep_hold_en();

  // keep the button pulled up during sleep, wake when it goes LOW
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BTN, 0);
  rtc_gpio_pulldown_dis((gpio_num_t)PIN_BTN);
  rtc_gpio_pullup_en((gpio_num_t)PIN_BTN);

  esp_deep_sleep_start();
}

void powerOff()
{
  sensorOk = false; // stop reading the sensor
  showMsg("Turning off...", "click to turn on");
  delay(600);
  waitRelease(); // if still held, it would wake up right away

  display.clearDisplay();
  oledFlush();
  if (i2cLock && xSemaphoreTake(i2cLock, pdMS_TO_TICKS(200)) == pdTRUE)
  {
    particleSensor.shutDown(); // sensor LEDs off, saves battery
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

// first thing in setup()
void powerOnCheck()
{
  // let go of the pins that were locked during sleep
  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)PIN_LED_R);
  gpio_hold_dis((gpio_num_t)PIN_BUZZER);
  rtc_gpio_deinit((gpio_num_t)PIN_BTN);
  pinMode(PIN_BTN, INPUT_PULLUP);

  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0)
  {
    // woken by the button, check it wasn't just noise
    uint32_t t = millis();
    while (btnDown() && millis() - t < DEBOUNCE_MS)
      delay(2);
    if (millis() - t < DEBOUNCE_MS)
      sleepNow();
  }

  waitRelease(); // so this same press doesn't turn it off again
}

// =====================================================
//  WiFi
// =====================================================
void wifiBegin()
{
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  wifiConnecting = true;
  wifiStart = millis();
  wifiLastTry = wifiStart;
}

// retries every 60 s, but only while we are not linked to the receiver
void wifiService()
{
  if (WiFi.status() == WL_CONNECTED)
  {
    wifiOk = true;
    wifiConnecting = false;
    return;
  }

  wifiOk = false;

  if (wifiConnecting)
  {
    if (millis() - wifiStart > 10000)
    { // give up after 10 s
      WiFi.disconnect(false);
      wifiConnecting = false;
    }
    return;
  }

  if (!paired && millis() - wifiLastTry > 60000)
    wifiBegin();
}

// =====================================================
//  Website upload (own task, so the sensor never waits for the network)
// =====================================================
void uploadTask(void *arg)
{
  WiFiClientSecure client;
  client.setInsecure(); // no certificate check, fine for a school project

  TickType_t lastWake = xTaskGetTickCount();
  for (;;)
  {
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(UPLOAD_MS)); // steady rhythm: one upload every UPLOAD_MS
    if (!wifiOk)
    {
      siteOk = false;
      continue;
    }

    bool ok = bpmReady();
    char body[256];
    snprintf(body, sizeof(body),
             "{\"id\":\"%s\",\"valid\":%d,\"bpm\":%d,\"hrv\":%d,\"ibi\":%d,\"quality\":%d,\"rhythm\":%d,\"spo2\":%d,\"alert\":%d}",
             DEVICE_ID, ok ? 1 : 0, ok ? (int)pulse.pubBpm : 0,
             ok ? (int)(pulse.pubRmssd + 0.5f) : 0, ok ? (int)pulse.pubLastIv : 0,
             pulse.pubFinger ? (int)pulse.pubQuality : 0, ok ? (int)pulse.pubRhythm : 0,
             pulse.pubFinger ? (int)pulse.pubSpo2 : 0, alertOn ? 1 : 0);

    HTTPClient http;
    http.setReuse(true); // keep the secure connection open between uploads
    http.setTimeout(3000);
    int code = -1;
    if (http.begin(client, SITE_URL))
    {
      http.addHeader("Content-Type", "application/json");
      http.addHeader("X-Device-Key", DEVICE_KEY);
      code = http.POST((uint8_t *)body, strlen(body));
      http.getString(); // read the answer so the connection can be reused
      http.end();
    }

    siteOk = (code == 200);
    if (!siteOk)
    {
      client.stop();
      Serial.printf("Website upload failed: %d\n", code);
      vTaskDelay(pdMS_TO_TICKS(2000)); // wait a bit before trying again
      lastWake = xTaskGetTickCount();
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
  peer.channel = 0; // 0 = use whatever channel we're on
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

// the callback looks different depending on the ESP32 core version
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

void sendPacket(const uint8_t *mac, uint8_t type, uint8_t bpm, uint8_t valid)
{
  Packet p = {MAGIC, type, bpm, valid, seqNo++};
  esp_now_send(mac, (uint8_t *)&p, sizeof(p));
}

void linkService()
{
  // the receiver answered
  if (gotAck)
  {
    gotAck = false;
    if (!paired || memcmp(ackMac, receiverMac, 6) != 0)
    {
      memcpy(receiverMac, ackMac, 6);
      addPeer(receiverMac);
      paired = true;
    }
  }

  // no answer for 4 s = receiver is gone
  if (paired && millis() - lastAck > 4000)
    paired = false;

  uint32_t now = millis();

  if (!paired)
  {
    // keep shouting "anyone there?" until the receiver answers
    if (now - lastBeacon >= 150)
    {
      sendPacket(BROADCAST_MAC, PKT_REQ, 0, 0);
      lastBeacon = now;
    }
    // not on WiFi, so jump between channels to let the receiver hear us
    if (!wifiOk && !wifiConnecting && now - lastHop >= 450)
    {
      channel = channel % 13 + 1;
      esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
      lastHop = now;
    }
  }
  else if (now - lastSend >= 500)
  {
    // linked: send the BPM twice a second
    bool valid = bpmReady();
    sendPacket(receiverMac, PKT_DATA, valid ? (uint8_t)pulse.pubBpm : 0, valid);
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

  // MAX30102: red + infrared LEDs, 200 samples/s averaged by 4 = 50 samples/s
  if (particleSensor.begin(Wire, I2C_SPEED_FAST))
  {
    particleSensor.setup(SENSOR_BRIGHTNESS, 4, 2, 200, 411, 4096);
    sensorOk = true;
    Serial.println("MAX30102 found");
    xTaskCreate(sensorTask, "pulse", 10240, NULL, 5, NULL); // runs above loop() and the website upload
  }
  else
  {
    Serial.println("MAX30102 not found, check SDA / SCL / 3V3 / GND");
    showMsg("MAX30102 not found", "check the wires");
    delay(1500);
  }

  // WiFi (wait up to 8 s)
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // keep the radio listening so we don't miss replies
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
    wifiOk = true;
    Serial.print("ESP32 IP address: ");
    Serial.println(WiFi.localIP());
    showMsg("WiFi connected", WIFI_SSID, WiFi.localIP().toString().c_str());
  }
  else
  {
    WiFi.disconnect(false);
    showMsg("WiFi not found", "continuing with", "ESP-NOW only");
  }
  wifiConnecting = false;
  delay(800);

  // ESP-NOW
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

  xTaskCreate(uploadTask, "upload", 12288, NULL, 1, NULL);

  Serial.print("Sender MAC: ");
  Serial.println(WiFi.macAddress());
}

void loop()
{
  // print the IP address every 5 s (so you can read it in the Serial Monitor any time)
  static uint32_t lastIpPrint = 0;
  if (wifiOk && millis() - lastIpPrint >= 5000)
  {
    lastIpPrint = millis();
    Serial.print("ESP32 IP address: ");
    Serial.println(WiFi.localIP());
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
}