/*
  Heart rate bracelet - receiver side
  Board: ESP32-C3 Super Mini, SSD1306 128x64 I2C OLED, 2 buttons, red LED, buzzer

  What it does:
   - listens for the sender bracelet over ESP-NOW and answers it, so the sender knows
     the receiver is there
   - big number in the middle: the heart rate the sender measures
   - bottom line: min/max, average, or link status (change with the page button)
   - if the BPM is under 55 or over 120: red LED, beeping buzzer and flashing screen
   - also joins the WiFi called "uu" (the same one as the sender), so both bracelets
     are on the same radio channel and ESP-NOW works
   - power button: press once = off, press again = on

  Wiring:
   OLED (I2C): GND = GND, VCC = 3V3, SDA = GPIO8, SCL = GPIO9
   Power button = GPIO4 to GND
   Page button  = GPIO5 to GND
   Passive buzzer + = GPIO1, - = GND
   Red LED + = GPIO2, LED - -> resistor -> GND

  Libraries: Adafruit SSD1306, Adafruit GFX Library
  platformio.ini:
    lib_deps =
      adafruit/Adafruit SSD1306
      adafruit/Adafruit GFX Library
  PlatformIO board: lolin_c3_mini  (or esp32-c3-devkitm-1)

  Note: this is a school project sensor, the values are NOT medical measurements.
*/

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// pins
#define PIN_SDA 8
#define PIN_SCL 9
#define PIN_BTN 4  // power button
#define PIN_PAGE 5 // page button
#define PIN_BUZZER 1
#define PIN_LED_R 2

// alert settings (same as the sender)
#define BPM_LOW 55       // under this = alert
#define BPM_HIGH 120     // over this = alert
#define ALERT_ON_MS 2000 // must stay out of range for 2 s before we alert
#define ALERT_HYST 2     // must come back 2 BPM inside the range before the alert stops
#define BUZZER_FREQ 2500 // passive buzzer tone in Hz

#define LINK_TIMEOUT_MS 4000 // no packet for 4 s = sender is gone
#define DEBOUNCE_MS 40       // button must be held this long to count as a press
#define NUM_PAGES 3          // 0 min/max, 1 average, 2 link status

// wifi (same as the sender)
const char *WIFI_SSID = "uu";
const char *WIFI_PASS = "12345678";

// the message we get from the sender (must match the sender code)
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

Adafruit_SSD1306 oled(128, 64, &Wire, -1);

// wifi state
bool wifiOk = false;
bool wifiConnecting = false;
uint32_t wifiStart = 0;
uint32_t wifiLastTry = 0;

// link state (written by the ESP-NOW callback, read in loop)
uint8_t senderMac[6] = {0};
volatile bool haveSender = false;
volatile bool ackPending = false;
volatile uint32_t lastRx = 0;
volatile uint8_t rxBpm = 0;
volatile bool rxValid = false;

uint8_t seqNo = 0;
uint8_t channel = 1;
uint32_t lastHop = 0;
uint32_t lastDraw = 0;
uint8_t page = 0;

// true while the sender is talking to us
bool linked()
{
  uint32_t last = lastRx; // read it before millis(), the callback can change it
  return haveSender && (millis() - last < LINK_TIMEOUT_MS);
}

// =====================================================
//  OLED
// =====================================================
// most OLEDs use address 0x3C, some use 0x3D
uint8_t findOled()
{
  const uint8_t addresses[] = {0x3C, 0x3D};
  for (uint8_t a : addresses)
  {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0)
      return a;
  }
  Serial.println("OLED not found, check SDA / SCL / VCC / GND");
  return 0x3C;
}

// print text in the middle of a row (size 1 letters are 6 pixels wide)
void printCentered(const char *text, int y, uint8_t size)
{
  int x = (128 - (int)strlen(text) * 6 * size) / 2;
  oled.setTextSize(size);
  oled.setCursor(x > 0 ? x : 0, y);
  oled.print(text);
}

void showMsg(const char *a, const char *b = "")
{
  oled.clearDisplay();
  printCentered(a, 20, 1);
  printCentered(b, 36, 1);
  oled.display();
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

// retries every 60 s, but only while the sender is not linked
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
      esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    }
    return;
  }

  if (!linked() && millis() - wifiLastTry > 60000)
    wifiBegin();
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
  if (p->magic != MAGIC)
    return;
  if (p->type != PKT_REQ && p->type != PKT_DATA)
    return;

  memcpy(senderMac, mac, 6);
  haveSender = true;
  lastRx = millis();

  if (p->type == PKT_DATA)
  {
    rxBpm = p->bpm;
    rxValid = (p->valid && p->bpm > 0);
  }
  else
  {
    rxValid = false; // the sender is still searching for us
  }

  ackPending = true; // loop() answers (sending from inside the callback is not safe)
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

void linkService()
{
  // answer the sender, this is how it knows we are here
  if (ackPending)
  {
    ackPending = false;
    uint8_t mac[6];
    memcpy(mac, senderMac, 6);
    if (addPeer(mac))
    {
      Packet p = {MAGIC, PKT_ACK, 0, 0, seqNo++};
      esp_now_send(mac, (uint8_t *)&p, sizeof(p));
    }
  }

  // not linked and not on WiFi: listen on one channel after the other
  // (the sender does the same when it has no WiFi, so we meet)
  uint32_t now = millis();
  if (!linked() && !wifiOk && !wifiConnecting && now - lastHop >= 1500)
  {
    channel = channel % 13 + 1;
    esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    lastHop = now;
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

  if (linked() && rxValid)
  {
    lostSince = 0;
    if (now - lastTick >= 1000)
    {
      lastTick = now;
      int b = rxBpm;
      if (statCount == 0)
      {
        statMin = b;
        statMax = b;
      }
      if (b < statMin)
        statMin = b;
      if (b > statMax)
        statMax = b;
      if (statCount < 65000)
      {
        statSum += b;
        statCount++;
      }
    }
  }
  else
  {
    // no heart rate for 5 s = start a new measurement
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
  // no link, no finger or still measuring: everything off
  if (!linked() || !rxValid)
  {
    alertOn = false;
    outSince = 0;
    digitalWrite(PIN_LED_R, LOW);
    buzzerSet(false);
    return;
  }

  int bpm = rxBpm;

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

  digitalWrite(PIN_LED_R, alertOn ? HIGH : LOW);
  buzzerSet(alertOn && (millis() / 250) % 2 == 0); // beep on/off every 250 ms
}

// =====================================================
//  Screen
// =====================================================
void drawScreen()
{
  char top[24];
  char big[8] = "--";
  char bottom[24];

  // top line and big number
  if (!linked())
    snprintf(top, sizeof(top), "Looking for sender");
  else if (!rxValid)
    snprintf(top, sizeof(top), "Waiting for finger");
  else
  {
    if (alertOn)
      snprintf(top, sizeof(top), "%s", rxBpm < BPM_LOW ? "LOW!" : "HIGH!");
    else
      snprintf(top, sizeof(top), "Heart rate (BPM)");
    snprintf(big, sizeof(big), "%d", (int)rxBpm);
  }

  // bottom line: chosen with the page button
  if (page == 2)
  {
    snprintf(bottom, sizeof(bottom), "TX:%s  WiFi:%s", linked() ? "OK" : "--", wifiOk ? "OK" : "--");
  }
  else if (statCount == 0)
  {
    snprintf(bottom, sizeof(bottom), "no data yet");
  }
  else if (page == 0)
  {
    snprintf(bottom, sizeof(bottom), "min %d  max %d", statMin, statMax);
  }
  else
  {
    snprintf(bottom, sizeof(bottom), "avg %d  %us", (int)(statSum / statCount), (unsigned)statCount);
  }

  oled.clearDisplay();
  printCentered(top, 0, 1);
  printCentered(big, 18, 4);
  printCentered(bottom, 56, 1);
  // the whole screen flashes while the alert is on
  oled.invertDisplay(alertOn && (millis() / 500) % 2 == 0);
  oled.display();
}

// =====================================================
//  Buttons
// =====================================================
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
    lastDraw = 0; // redraw right away
  }
}

bool btnDown()
{
  return digitalRead(PIN_BTN) == LOW;
}

// wait until the button is let go (and stays let go)
void waitRelease()
{
  uint32_t upSince = 0;

  for (;;)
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

// "Off" is light sleep: light sleep can be woken by any GPIO, so the button on GPIO4 works.
// When the button is pressed again the board restarts.
void powerOff()
{
  alertOn = false;
  buzzerSet(false);
  digitalWrite(PIN_LED_R, LOW);

  oled.invertDisplay(false); // an alert flash may have left it inverted
  showMsg("Turning off...", "click to turn on");
  delay(600);
  waitRelease(); // if still held, it would wake up right away

  oled.clearDisplay();
  oled.display();
  oled.ssd1306_command(SSD1306_DISPLAYOFF);

  esp_now_deinit();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);

  gpio_wakeup_enable((gpio_num_t)PIN_BTN, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();

  do
  {
    esp_light_sleep_start();
    delay(DEBOUNCE_MS); // check it was a real press, not noise
  } while (!btnDown());

  waitRelease(); // so this same press doesn't turn it off again
  ESP.restart();
}

void powerButtonService()
{
  static uint32_t downSince = 0;
  static bool armed = false; // true once we have seen the button let go

  if (!btnDown())
  {
    armed = true;
    downSince = 0;
    return;
  }
  if (!armed)
    return; // still held from start-up, or wired so it is always pressed
  if (!downSince)
    downSince = millis();
  if (millis() - downSince >= DEBOUNCE_MS)
    powerOff();
}

// =====================================================
//  setup and loop
// =====================================================
void setup()
{
  Serial.begin(115200);

  pinMode(PIN_BTN, INPUT_PULLUP);
  pinMode(PIN_PAGE, INPUT_PULLUP);
  pinMode(PIN_LED_R, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);

  Wire.begin(PIN_SDA, PIN_SCL);
  // periphBegin = false: keep the pins we just set in Wire.begin
  if (!oled.begin(SSD1306_SWITCHCAPVCC, findOled(), true, false))
    Serial.println("OLED start failed");
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextWrap(false);
  showMsg("Receiver", "starting...");

  // WiFi (wait up to 8 s)
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // keep the radio listening so we don't miss packets
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);

  showMsg("Searching WiFi:", WIFI_SSID);
  wifiBegin();
  while (millis() - wifiStart < 8000 && WiFi.status() != WL_CONNECTED)
  {
    powerButtonService(); // so it can be turned off while searching
    delay(20);
  }

  if (WiFi.status() == WL_CONNECTED)
  {
    wifiOk = true;
    showMsg("WiFi connected", WIFI_SSID);
  }
  else
  {
    WiFi.disconnect(false);
    showMsg("WiFi not found", "ESP-NOW only");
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
  if (!wifiOk)
    esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);

  Serial.print("Receiver MAC: ");
  Serial.println(WiFi.macAddress());
}

void loop()
{
  powerButtonService();
  pageButtonService();
  wifiService();
  linkService();
  statsService();
  alertService();

  if (millis() - lastDraw >= 250)
  {
    drawScreen();
    lastDraw = millis();
  }
}
