/*
  Heart rate bracelet - sender side
  Board: ESP32-S2 mini, MAX30102 pulse oximeter (I2C), SSD1306 OLED

  What it does:
   - reads the MAX30102 (red + infrared light) and works out: heart rate (BPM),
     SpO2 (blood oxygen), HRV, beat interval, signal quality and the heart rhythm
   - the OLED has 3 pages, the page button (GPIO14) changes between them:
        page 1 = BPM (+ min / avg / max of this measurement)
        page 2 = SpO2
        page 3 = RHYTHM: graph of the heart beat, HRV and a note that says
                 "Your heart beat is regular" or "Your heart beat is irregular"
   - tries to join the WiFi called "uu"
   - while on WiFi, sends BPM, HRV, beat gap, quality, SpO2 and the rhythm flag to the
     website every 3 s (top line of the screen shows Web:OK when the website accepts it)
   - looks for the receiver bracelet and sends it the BPM over ESP-NOW
   - if the BPM is under 55 or over 120 the red LED lights up and the buzzer beeps

  Wiring:
   MAX30102: VIN = 3V3, GND = GND, SDA = GPIO8, SCL = GPIO9   (INT pin not used)
   OLED:     VDD = 3V3, GND = GND, SDA = GPIO8, SCL = GPIO9   (same two wires as the MAX30102)
   Passive buzzer + = GPIO1, - = GND
   Red LED + = GPIO2, LED - -> resistor -> GND
   Power button = GPIO4 to GND (press once = off, press again = on)
   Page button  = GPIO14 to GND (changes the page on the screen)
   Battery: LiPo -> TP4056, TP4056 OUT+ -> VBUS (5V pin), OUT- -> GND

  Libraries: Adafruit GFX, Adafruit SSD1306
  (the MAX30102 is read directly over I2C, no extra library needed)
  PlatformIO board: lolin_s2_mini

  Note: this is a school project sensor. The BPM, SpO2 and the "irregular" note are
  NOT medical measurements and can not diagnose anything.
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
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <math.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// pins
#define PIN_SDA 8 // I2C data  (MAX30102 + OLED)
#define PIN_SCL 9 // I2C clock (MAX30102 + OLED)
#define PIN_BUZZER 1
#define PIN_LED_R 2
#define PIN_BTN 4   // power button, must be an RTC pin (GPIO0-21 on the S2) so it can wake from deep sleep
#define PIN_PAGE 14 // page button

// alert settings
#define BPM_LOW 55       // under this = alert
#define BPM_HIGH 120     // over this = alert
#define ALERT_ON_MS 2000 // must stay out of range for 2 s before we alert (no false alarms)
#define ALERT_HYST 2     // must come back 2 BPM inside the range before the alert stops
#define BUZZER_FREQ 2500 // passive buzzer tone in Hz

#define DEBOUNCE_MS 40 // button must be held this long to count as a press

#define DEBUG_SERIAL 1 // print the sensor values once per second (helps with tuning)

// wifi
const char *WIFI_SSID = "uu";
const char *WIFI_PASS = "12345678";

// website: run "python3 app.py new-device" on the site to get the ID number and key
const char *SITE_URL = "https://YOURNAME.pythonanywhere.com/api/data";
const char *DEVICE_ID = "12345678";
const char *DEVICE_KEY = "PUT_YOUR_DEVICE_KEY_HERE";
#define UPLOAD_MS 3000        // send to the website every 3 s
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
//  I2C lock: the MAX30102 task and the OLED (loop) share the same two wires,
//  so only one of them may talk at a time.
// =====================================================
SemaphoreHandle_t i2cMutex = NULL;

static inline void i2cLock()
{
  if (i2cMutex)
    xSemaphoreTake(i2cMutex, portMAX_DELAY);
}

static inline void i2cUnlock()
{
  if (i2cMutex)
    xSemaphoreGive(i2cMutex);
}

// =====================================================
//  MAX30102 driver (small, only what we need)
//  SpO2 mode: red + infrared LED, 400 samples/s averaged by 4 = 100 samples/s
// =====================================================
#define MAX_ADDR 0x57
#define REG_FIFO_WR 0x04
#define REG_FIFO_RD 0x06
#define REG_FIFO_DATA 0x07
#define REG_FIFO_CFG 0x08
#define REG_MODE 0x09
#define REG_SPO2_CFG 0x0A
#define REG_LED_RED 0x0C
#define REG_LED_IR 0x0D
#define REG_PART_ID 0xFF
#define MAX_LED_CURRENT 0x3C // 0x3C = 12 mA. Signal too weak? raise it. Value stuck at max? lower it.
#define SENSOR_CHUNK 16      // samples we read per I2C transfer

volatile bool sensorOk = false;    // true when the MAX30102 answers
volatile uint32_t sensorEpoch = 0; // goes up every time the sensor is (re)started

// all the functions below must be called with the I2C lock taken
bool maxWrite(uint8_t reg, uint8_t val)
{
  Wire.beginTransmission(MAX_ADDR);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}

int maxRead(uint8_t reg)
{
  Wire.beginTransmission(MAX_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission() != 0)
    return -1;
  if (Wire.requestFrom((uint8_t)MAX_ADDR, (uint8_t)1) != 1)
    return -1;
  return Wire.read();
}

void maxClearFifo()
{
  maxWrite(REG_FIFO_WR, 0);
  maxWrite(0x05, 0); // overflow counter
  maxWrite(REG_FIFO_RD, 0);
}

// reads the waiting samples, returns how many (0 = none, -1 = I2C error)
int maxReadSamples(uint32_t *red, uint32_t *ir, int maxN)
{
  int wr = maxRead(REG_FIFO_WR);
  int rd = maxRead(REG_FIFO_RD);
  if (wr < 0 || rd < 0)
    return -1;

  int n = (wr - rd) & 31;
  if (n > maxN)
    n = maxN;
  if (n == 0)
    return 0;

  Wire.beginTransmission(MAX_ADDR);
  Wire.write(REG_FIFO_DATA);
  if (Wire.endTransmission() != 0)
    return -1;

  uint8_t bytes = (uint8_t)(n * 6);
  if (Wire.requestFrom((uint8_t)MAX_ADDR, bytes) != bytes)
    return -1;

  for (int i = 0; i < n; i++)
  {
    uint32_t r = 0, v = 0;
    for (int k = 0; k < 3; k++)
      r = (r << 8) | (uint32_t)Wire.read();
    for (int k = 0; k < 3; k++)
      v = (v << 8) | (uint32_t)Wire.read();
    red[i] = r & 0x3FFFF; // 18 bit
    ir[i] = v & 0x3FFFF;
  }
  return n;
}

// start (or restart) the sensor. Returns false if it does not answer.
bool sensorBegin()
{
  bool ok = false;

  i2cLock();
  if (maxRead(REG_PART_ID) == 0x15) // MAX30102 / MAX30105 part ID
  {
    maxWrite(REG_MODE, 0x40); // reset
    uint32_t t = millis();
    while (millis() - t < 100)
    {
      int m = maxRead(REG_MODE);
      if (m >= 0 && !(m & 0x40))
        break;
      delay(2);
    }
    maxWrite(REG_FIFO_CFG, 0x5F); // average 4 samples, rollover on
    maxWrite(REG_SPO2_CFG, 0x2F); // ADC range 4096 nA, 400 samples/s, 411 us pulse (18 bit)
    maxWrite(REG_LED_RED, MAX_LED_CURRENT);
    maxWrite(REG_LED_IR, MAX_LED_CURRENT);
    maxWrite(REG_MODE, 0x03); // SpO2 mode (red + IR)
    maxClearFifo();
    ok = true;
  }
  i2cUnlock();

  if (ok)
  {
    sensorEpoch++;
    sensorOk = true;
  }
  return ok;
}

// switch the LEDs off (before deep sleep, otherwise the sensor keeps using battery)
void sensorShutdown()
{
  sensorOk = false;
  i2cLock();
  maxWrite(REG_MODE, 0x80); // SHDN
  i2cUnlock();
}

// =====================================================
//  Heart rate, SpO2 and rhythm from the MAX30102
// =====================================================
#define PPG_INVERT 1 // 1 = a beat makes the IR value go DOWN (normal for this sensor). If the BPM looks wrong, try 0.

#define PULSE_HZ 100             // samples per second
#define PULSE_WIN (3 * PULSE_HZ) // look at the last 3 seconds
#define LP_N 4                   // smoothing over 4 samples
#define FINGER_IR_MIN 30000      // IR value under this = no finger on the sensor
#define IR_SATURATED 250000      // IR value over this = sensor is overloaded
#define MIN_AMP 40               // smaller pulse than this (IR counts) = no pulse
#define MAX_AMP 6000             // bigger than this = movement, not a pulse
#define SNR_MIN 6                // pulse must be 6x bigger than the noise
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

// SpO2
#define SPO2_WARM 500        // samples (5 s) of good signal before SpO2 is shown
#define SPO2_CAL_OFFSET 0.0f // add/subtract here to match a real finger oximeter

// rhythm (regular / irregular)
#define RR_KEEP 12        // the last 12 beat gaps are checked
#define RR_NEEDED 8       // gaps needed before we say anything
#define RR_BIG_DIFF 0.15f // a gap that is 15% longer/shorter than the one before = "jump"
#define RR_BIG_COUNT 4    // this many jumps in the last gaps = irregular (one odd beat alone is not enough)
#define RR_MIN_QUALITY 15 // signal quality needed to judge the rhythm

// graph of the heart beat (one point per pixel column)
#define GRAPH_W 128
#define GRAPH_DECIM 3 // 100 Hz / 3 = 33 points per second -> 128 points = about 3.9 s

struct PulseDetector
{
  // results the rest of the program reads
  volatile int pubBpm = 0;
  volatile uint8_t pubCount = 0;
  volatile bool pubFinger = false;  // finger on and signal is good
  volatile bool pubPresent = false; // something is on the sensor (enough IR light comes back)
  volatile bool pubSettling = false;
  volatile bool pubSaturated = false; // sensor overloaded
  volatile bool beatFlag = false;
  volatile int pubSpo2 = 0; // 0 = not known
  volatile bool pubIrregular = false;
  volatile bool pubRhythmReady = false;
  volatile uint8_t gHead = 0; // where the graph starts (oldest point)

  uint8_t pubQuality = 0; // signal quality 0-100
  uint16_t pubLastIv = 0; // last beat-to-beat gap in ms (0 = not known)
  float pubRmssd = 0;     // HRV in ms (0 = not known)
  uint32_t pubIr = 0;     // latest raw IR value
  uint32_t pubRed = 0;    // latest raw red value
  uint16_t pubAmp = 0;    // size of the pulse wave (IR counts)
  float gbuf[GRAPH_W] = {};

  float timeScale = 1.0f; // fixes the small speed error of the sensor clock

  // internal stuff
  uint32_t n = 0;
  uint32_t lastBeatT = 0;
  uint32_t fingerT = 0;
  uint32_t sinceClear = 0;
  int32_t ma[LP_N] = {};
  uint8_t maIdx = 0;
  int32_t maSum = 0;
  float base = 0, dc = 0, hi = 0, lo = 0, noise = 0, s1 = 0, s2 = 0;
  float win[PULSE_WIN] = {};
  uint16_t winIdx = 0;
  uint16_t offCount = 0;
  bool armed = true;
  bool started = false;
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

  // rhythm
  uint16_t rr[RR_KEEP] = {};
  uint8_t rrCount = 0;
  uint8_t irrScore = 0;

  // SpO2
  bool spoInit = false;
  uint16_t spoCount = 0;
  float rLp = 0, iLp = 0, rDc = 0, iDc = 0, rMean = 0, iMean = 0, rPow = 0, iPow = 0;
  float spo2Smooth = 0;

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
    pubLastIv = 0;
    rrCount = 0;
    irrScore = 0;
    pubIrregular = false;
    pubRhythmReady = false;
  }

  // start from zero again (used when the sensor was reconnected)
  void restart()
  {
    started = false;
    fingerOn = false;
    n = 0;
    resetBeats();
    spoInit = false;
    spo2Smooth = 0;
    pubSpo2 = 0;
    pubFinger = false;
    timeScale = 1.0f;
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
    }
    else
    {
      pubRmssd = 0;
    }
  }

  // rhythm check: looks at ALL believable beat gaps (also the ones the BPM filter throws away).
  // If the gap jumps a lot from one beat to the next, several times, the rhythm is irregular.
  void pushRr(uint32_t ms)
  {
    if (rrCount < RR_KEEP)
    {
      rr[rrCount++] = (uint16_t)ms;
    }
    else
    {
      for (uint8_t i = 1; i < RR_KEEP; i++)
        rr[i - 1] = rr[i];
      rr[RR_KEEP - 1] = (uint16_t)ms;
    }

    if (rrCount < RR_NEEDED)
    {
      pubRhythmReady = false;
      return;
    }
    if (qualSmooth < RR_MIN_QUALITY)
      return; // bad signal: keep the old answer, don't guess

    float mean = 0;
    for (uint8_t i = 0; i < rrCount; i++)
      mean += rr[i];
    mean /= rrCount;

    uint8_t big = 0;
    for (uint8_t i = 1; i < rrCount; i++)
    {
      if (fabsf((float)rr[i] - (float)rr[i - 1]) > RR_BIG_DIFF * mean)
        big++;
    }

    // the answer only changes after a few beats in a row (so the note doesn't flicker)
    if (big >= RR_BIG_COUNT)
    {
      if (irrScore < 4)
        irrScore++;
    }
    else if (irrScore > 0)
    {
      irrScore--;
    }

    if (irrScore >= 2)
      pubIrregular = true;
    else if (irrScore == 0)
      pubIrregular = false;

    pubRhythmReady = true;
  }

  // add a new gap between two beats (in ms) and update the BPM
  void addInterval(uint32_t ms)
  {
    if (ms < IV_MIN_MS || ms > IV_MAX_MS)
      return; // not a real heartbeat gap

    pushRr(ms);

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

  // feed one sample (IR and red value, 0-262143) together with its time (ms)
  void update(uint32_t irRaw, uint32_t redRaw, uint32_t t)
  {
    int32_t x = (int32_t)irRaw;
    n++;

    // first sample: fill all the filters with it
    if (!started)
    {
      for (int i = 0; i < LP_N; i++)
        ma[i] = x;
      maSum = LP_N * x;
      base = dc = s1 = s2 = (float)x;
      started = true;
      clearWindow();
    }

    // smooth the signal
    maSum += x - ma[maIdx];
    ma[maIdx] = x;
    maIdx = (maIdx + 1) % LP_N;
    float s = maSum / (float)LP_N;

    // slow average of the level: tells us if there is a finger (or if the sensor is overloaded)
    dc += (s - dc) * (1.0f / 50.0f);
    bool saturated = (dc > IR_SATURATED);
    bool noFinger = (dc < FINGER_IR_MIN);
    bool railed = saturated || noFinger;

    // baseline follows fast while searching for a finger, slow once we have one
    float follow = fingerOn ? (1.0f / 150.0f) : (1.0f / 40.0f);
    base += (s - base) * follow;

    // no finger, or the level just jumped (finger landed): forget the old wave
    if (railed || (!fingerOn && fabsf(s - base) > MAX_AMP))
    {
      base = s;
      clearWindow();
    }

    // noise level (the second difference ignores the slow pulse wave)
    noise += (fabsf(s - 2 * s1 + s2) - noise) * (1.0f / 100.0f);
    s2 = s1;
    s1 = s;

    // the pulse wave: a beat should go UP
    // (the MAX30102 value goes DOWN when more blood is under the sensor, so we flip it)
#if PPG_INVERT
    float wave = base - s;
#else
    float wave = s - base;
#endif

    // keep the last 3 seconds and find the highest and lowest point
    win[winIdx] = wave;
    winIdx = (winIdx + 1) % PULSE_WIN;
    if (sinceClear < 100000)
      sinceClear++;

    if (n % 5 == 0)
    { // 20 times per second is enough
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

    // is there a finger? Easy to start, harder to lose (so it doesn't flicker)
    bool okEnter = (sinceClear > 100 && height > MIN_AMP && height < MAX_AMP && height > SNR_MIN * noise);
    bool okStay = (height > MIN_AMP * 0.5f && height < MAX_AMP * 1.5f && height > SNR_MIN * 0.5f * noise);

    if (railed)
    {
      if (fingerOn)
      {
        fingerOn = false;
        resetBeats();
      }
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
            addInterval((uint32_t)((float)(tb - lastBeatT) * timeScale + 0.5f));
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

    // ---------- SpO2: compare how much the red and the IR light pulse ----------
    float rv = (float)redRaw;
    float iv_ = (float)irRaw;
    if (railed)
    {
      spoInit = false;
      spo2Smooth = 0;
    }
    else
    {
      if (!spoInit)
      {
        rLp = rDc = rMean = rv;
        iLp = iDc = iMean = iv_;
        rPow = iPow = 0;
        spoCount = 0;
        spoInit = true;
      }
      // same filters on both colors, so the ratio between them stays correct
      rLp += (rv - rLp) * 0.4f;
      iLp += (iv_ - iLp) * 0.4f;
      rDc += (rLp - rDc) * 0.01f;
      iDc += (iLp - iDc) * 0.01f;
      float ar = rLp - rDc;
      float ai = iLp - iDc;
      rPow += (ar * ar - rPow) * (1.0f / 300.0f);
      iPow += (ai * ai - iPow) * (1.0f / 300.0f);
      rMean += (rv - rMean) * (1.0f / 300.0f);
      iMean += (iv_ - iMean) * (1.0f / 300.0f);
      if (spoCount < 60000)
        spoCount++;

      if (fingerOn && !settling && spoCount >= SPO2_WARM && rPow > 0 && iPow > 0 && rMean > 0 && iMean > 0)
      {
        float R = (sqrtf(rPow) / rMean) / (sqrtf(iPow) / iMean);
        if (R > 0.2f && R < 2.0f)
        {
          float sp = -45.060f * R * R + 30.354f * R + 94.845f + SPO2_CAL_OFFSET;
          sp = clampf(sp, 70.0f, 100.0f);
          if (spo2Smooth <= 0)
            spo2Smooth = sp;
          else
            spo2Smooth += (sp - spo2Smooth) * 0.01f;
        }
      }
      else if (!fingerOn)
      {
        spo2Smooth = 0;
      }
    }
    pubSpo2 = (fingerOn && !settling) ? (int)(spo2Smooth + 0.5f) : 0;

    // graph of the beat (one point every GRAPH_DECIM samples)
    if (n % GRAPH_DECIM == 0)
    {
      gbuf[gHead] = railed ? 0.0f : wave;
      gHead = (uint8_t)((gHead + 1) % GRAPH_W);
    }

    // publish the results
    pubBpm = (int)(smoothBpm + 0.5f);
    pubCount = ivCount;
    pubFinger = fingerOn;
    pubSettling = settling;
    pubSaturated = saturated;
    pubPresent = !railed;
    pubQuality = (uint8_t)(qualSmooth + 0.5f);
    pubIr = irRaw;
    pubRed = redRaw;
    prevWave = wave;
    prevT = t;
    pubAmp = (uint16_t)clampf(height, 0.0f, 65000.0f);
  }
};

PulseDetector pulse;
volatile uint32_t beatFlashUntil = 0;

// true when we have a real BPM we can trust
bool bpmReady()
{
  return pulse.pubFinger && !pulse.pubSettling && pulse.pubCount >= IV_NEEDED && pulse.pubBpm > 0;
}

// true when we have a SpO2 value
bool spo2Ready()
{
  return pulse.pubFinger && !pulse.pubSettling && pulse.pubSpo2 > 0;
}

// =====================================================
//  Sensor task: reads the MAX30102 every 10 ms and gives every sample its time.
//  (It runs on its own so the screen, WiFi and the website upload can never make us lose a sample.)
// =====================================================
void sensorTask(void *arg)
{
  TickType_t lastWake = xTaskGetTickCount();
  uint32_t redBuf[SENSOR_CHUNK];
  uint32_t irBuf[SENSOR_CHUNK];
  uint32_t myEpoch = 0;
  uint32_t samples = 0;
  uint32_t t0 = 0;
  uint32_t lastGot = 0;
  uint8_t fails = 0;

  for (;;)
  {
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(10));

    if (!sensorOk)
      continue;

    // sensor was (re)started: begin from zero
    if (myEpoch != sensorEpoch)
    {
      myEpoch = sensorEpoch;
      samples = 0;
      t0 = millis();
      lastGot = t0;
      fails = 0;
      pulse.restart();
    }

    i2cLock();
    int got = maxReadSamples(redBuf, irBuf, SENSOR_CHUNK);
    i2cUnlock();

    if (got < 0)
    {
      if (++fails > 30) // 0.3 s of errors = sensor unplugged
        sensorOk = false;
      continue;
    }
    fails = 0;

    if (got == 0)
    {
      // no new samples for 0.4 s: the FIFO got stuck, empty it
      if (millis() - lastGot > 400)
      {
        i2cLock();
        maxClearFifo();
        i2cUnlock();
        lastGot = millis();
      }
      continue;
    }
    lastGot = millis();

    for (int i = 0; i < got; i++)
    {
      samples++;
      uint32_t t = samples * (1000 / PULSE_HZ); // time from the sample count = no jitter
      pulse.update(irBuf[i], redBuf[i], t);

      if (pulse.beatFlag)
      {
        pulse.beatFlag = false;
        beatFlashUntil = millis() + 120;
      }
    }

    // over a long time compare the sensor clock with the ESP clock (fixes a small speed error)
    uint32_t el = millis() - t0;
    if (el > 20000)
      pulse.timeScale = clampf((float)el / ((float)samples * (1000.0f / PULSE_HZ)), 0.9f, 1.1f);
  }
}

// if the sensor is missing / unplugged, try again every 3 s
void sensorService()
{
  static uint32_t lastTry = 0;
  if (sensorOk)
    return;
  if (millis() - lastTry < 3000)
    return;
  lastTry = millis();
  sensorBegin();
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
//  Page button (changes the page on the screen)
// =====================================================
#define NUM_PAGES 3
// 0 = BPM, 1 = SpO2, 2 = rhythm (graph + HRV + regular/irregular note)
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
// send the screen to the OLED (the I2C lock keeps the MAX30102 task from talking at the same time)
void displayShow()
{
  i2cLock();
  display.display();
  i2cUnlock();
}

// bottom line of the screen: the website ID number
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
  displayShow();
}

// top line: receiver link, wifi, page number
void drawHeader()
{
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print(paired ? "RX:OK" : "RX:--");
  display.setCursor(42, 0);
  display.print(siteOk ? "Web:OK" : (wifiOk ? "WiFi:OK" : "WiFi:--"));
  char pg[8];
  snprintf(pg, sizeof(pg), "%d/%d", page + 1, NUM_PAGES);
  display.setCursor(104, 0);
  display.print(pg);
}

// tells the user what is going on (used when there is no number to show yet)
void drawStatus(int y)
{
  display.setTextSize(1);
  display.setCursor(0, y);

  if (!sensorOk)
  {
    display.print("MAX30102 not found");
    display.setCursor(0, y + 12);
    display.print("check SDA=8 SCL=9");
  }
  else if (pulse.pubSaturated)
  {
    display.print("Too much light,");
    display.setCursor(0, y + 12);
    display.print("press more lightly");
  }
  else if (!pulse.pubPresent)
  {
    display.print("Place finger on");
    display.setCursor(0, y + 12);
    display.print("the sensor");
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
void drawBeatDot()
{
  if (millis() < beatFlashUntil)
    display.fillCircle(118, 17, 3, SSD1306_WHITE);
}

// ---------- page 1: BPM ----------
void drawPageBpm()
{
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
    drawStatus(13);
  }

  drawBeatDot();

  display.drawFastHLine(0, 35, 128, SSD1306_WHITE);
  display.setTextSize(1);
  char buf[28];
  if (statCount > 0)
  {
    snprintf(buf, sizeof(buf), "min %d avg %d max %d", statMin, (int)(statSum / statCount), statMax);
    display.setCursor(0, 38);
    display.print(buf);
  }
  else
  {
    display.setCursor(0, 38);
    display.print("no data yet");
  }
  if (bpmReady() && pulse.pubLastIv > 0)
  {
    snprintf(buf, sizeof(buf), "beat gap %dms", (int)pulse.pubLastIv);
    display.setCursor(0, 46);
    display.print(buf);
  }
}

// ---------- page 2: SpO2 ----------
void drawPageSpo2()
{
  if (spo2Ready())
  {
    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", (int)pulse.pubSpo2);
    display.setTextSize(3);
    display.setCursor(0, 11);
    display.print(buf);
    display.setTextSize(2);
    display.setCursor(64, 17);
    display.print("SpO2");
  }
  else
  {
    drawStatus(13);
  }

  drawBeatDot();

  display.drawFastHLine(0, 35, 128, SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 38);
  display.print("Blood oxygen level");
  display.setCursor(0, 46);
  display.print("estimate, not medical");
}

// ---------- page 3: rhythm ----------
// draws the last ~4 seconds of the heart beat, scaled to fit the box
void drawGraph(int x, int y, int w, int h)
{
  display.drawRect(x, y, w, h, SSD1306_WHITE);

  float mn = 1e9f, mx = -1e9f;
  for (int i = 0; i < GRAPH_W; i++)
  {
    float v = pulse.gbuf[i];
    if (v < mn)
      mn = v;
    if (v > mx)
      mx = v;
  }
  float range = mx - mn;
  if (range < MIN_AMP)
    range = MIN_AMP; // don't blow up the noise when there is no real pulse

  uint8_t head = pulse.gHead;
  int prevY = 0;
  for (int i = 0; i < GRAPH_W && i < w; i++)
  {
    float v = pulse.gbuf[(head + i) % GRAPH_W];
    int py = y + h - 3 - (int)((v - mn) / range * (h - 6));
    if (i > 0)
      display.drawLine(x + i - 1, prevY, x + i, py, SSD1306_WHITE);
    prevY = py;
  }
}

void drawPageRhythm()
{
  if (!sensorOk || !pulse.pubPresent || pulse.pubSaturated)
  {
    drawStatus(13);
  }
  else
  {
    drawGraph(0, 9, 128, 25);
  }

  // HRV + BPM line
  char buf[28];
  display.setTextSize(1);
  display.setCursor(0, 36);
  if (bpmReady() && pulse.pubRmssd > 0)
    snprintf(buf, sizeof(buf), "HRV %dms  BPM %d", (int)(pulse.pubRmssd + 0.5f), (int)pulse.pubBpm);
  else
    snprintf(buf, sizeof(buf), "HRV --");
  display.print(buf);

  // the note
  bool known = pulse.pubFinger && !pulse.pubSettling && pulse.pubRhythmReady;
  if (!known)
  {
    display.drawFastHLine(0, 45, 128, SSD1306_WHITE);
    display.setCursor(0, 47);
    display.print("Checking rhythm...");
    display.setCursor(0, 56);
    display.print("keep still");
  }
  else if (pulse.pubIrregular)
  {
    // white box with black text so it is easy to notice
    display.fillRect(0, 45, 128, 19, SSD1306_WHITE);
    display.setTextColor(SSD1306_BLACK);
    display.setCursor(2, 47);
    display.print("Your heart beat is");
    display.setCursor(2, 56);
    display.print("irregular");
    display.setTextColor(SSD1306_WHITE);
  }
  else
  {
    display.drawFastHLine(0, 45, 128, SSD1306_WHITE);
    display.setCursor(0, 47);
    display.print("Your heart beat is");
    display.setCursor(0, 56);
    display.print("regular");
  }
}

void drawScreen()
{
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  drawHeader();

  switch (page)
  {
  case 0:
    drawPageBpm();
    drawId();
    break;
  case 1:
    drawPageSpo2();
    drawId();
    break;
  default:
    drawPageRhythm(); // no ID line here, the note needs the space
    break;
  }

  displayShow();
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
  showMsg("Turning off...", "click to turn on");
  delay(600);
  waitRelease(); // if still held, it would wake up right away

  sensorShutdown(); // MAX30102 LEDs off, otherwise it keeps draining the battery

  i2cLock();
  display.clearDisplay();
  display.display();
  display.ssd1306_command(SSD1306_DISPLAYOFF);
  i2cUnlock();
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

  for (;;)
  {
    vTaskDelay(pdMS_TO_TICKS(UPLOAD_MS));
    if (!wifiOk)
    {
      siteOk = false;
      continue;
    }

    bool ok = bpmReady();
    bool sp = spo2Ready();
    bool rh = pulse.pubFinger && !pulse.pubSettling && pulse.pubRhythmReady;
    char body[280];
    snprintf(body, sizeof(body),
             "{\"id\":\"%s\",\"valid\":%d,\"bpm\":%d,\"hrv\":%d,\"ibi\":%d,\"quality\":%d,\"alert\":%d,\"spo2\":%d,\"irregular\":%d}",
             DEVICE_ID, ok ? 1 : 0, ok ? (int)pulse.pubBpm : 0,
             ok ? (int)(pulse.pubRmssd + 0.5f) : 0, ok ? (int)pulse.pubLastIv : 0,
             pulse.pubFinger ? (int)pulse.pubQuality : 0, alertOn ? 1 : 0,
             sp ? (int)pulse.pubSpo2 : 0, (rh && pulse.pubIrregular) ? 1 : 0);

    HTTPClient http;
    http.setReuse(true); // keep the secure connection open between uploads
    http.setTimeout(6000);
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

  i2cMutex = xSemaphoreCreateMutex();

  pinMode(PIN_LED_R, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  pinMode(PIN_PAGE, INPUT_PULLUP);

  // I2C: OLED (0x3C) and MAX30102 (0x57) share the same two wires
  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);

  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C))
    Serial.println("OLED not found");
  showMsg("Sender starting...");

  // MAX30102
  if (sensorBegin())
  {
    Serial.println("MAX30102 OK");
  }
  else
  {
    Serial.println("MAX30102 not found");
    showMsg("MAX30102 not found", "check SDA=8 SCL=9", "will keep trying");
    delay(1500);
  }
  xTaskCreate(sensorTask, "max30102", 6144, NULL, 5, NULL); // runs above loop() and the website upload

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
    showMsg("WiFi connected", WIFI_SSID);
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
  powerButtonService();
  pageButtonService();
  statsService();
  wifiService();
  linkService();
  alertService();
  sensorService();

  if (millis() - lastDraw >= 250)
  {
    drawScreen();
    lastDraw = millis();
  }

#if DEBUG_SERIAL
  static uint32_t lastDbg = 0;
  if (millis() - lastDbg >= 1000)
  {
    lastDbg = millis();
    if (Serial)
      Serial.printf("IR %lu RED %lu amp %u q %u | BPM %d SpO2 %d HRV %.0f | rhythm %s | scale %.3f\n",
                    (unsigned long)pulse.pubIr, (unsigned long)pulse.pubRed, (unsigned)pulse.pubAmp,
                    (unsigned)pulse.pubQuality, (int)pulse.pubBpm, (int)pulse.pubSpo2, pulse.pubRmssd,
                    pulse.pubRhythmReady ? (pulse.pubIrregular ? "IRREGULAR" : "regular") : "checking",
                    pulse.timeScale);
  }
#endif
}