/*
  Heart rate bracelet - receiver side
  Board: ESP32-S3 DevKitC-1 (N16R8), SSD1306 OLED, red LED, buzzer

  What it does:
   - listens for the sender bracelet over ESP-NOW and answers it, so the sender knows
     the receiver is there
   - shows the heart rate the sender measures (big number) and the lowest / average /
     highest BPM of this measurement
   - if the BPM is under 55 or over 120: red LED, beeping buzzer and a flashing screen
   - also joins the WiFi called "uu" (the same one as the sender), so both bracelets
     are on the same radio channel and ESP-NOW works

  Wiring:
   OLED: SDA = GPIO8, SCL = GPIO9, VDD = 3V3, GND = GND
   Passive buzzer + = GPIO1, - = GND
   Red LED + = GPIO2, LED - -> resistor -> GND

  Libraries: Adafruit GFX, Adafruit SSD1306
  PlatformIO board: esp32-s3-devkitc-1

  Note: this is a school project sensor, the values are NOT medical measurements.
*/

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// pins
#define PIN_SDA 8
#define PIN_SCL 9
#define PIN_BUZZER 1
#define PIN_LED_R 2

// alert settings (same as the sender)
#define BPM_LOW 55       // under this = alert
#define BPM_HIGH 120     // over this = alert
#define ALERT_ON_MS 2000 // must stay out of range for 2 s before we alert
#define ALERT_HYST 2     // must come back 2 BPM inside the range before the alert stops
#define BUZZER_FREQ 2500 // passive buzzer tone in Hz

#define LINK_TIMEOUT_MS 4000 // no packet for 4 s = sender is gone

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

Adafruit_SSD1306 display(128, 64, &Wire, -1);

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

// true while the sender is talking to us
bool linked()
{
  return haveSender && (millis() - lastRx < LINK_TIMEOUT_MS);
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
  // (the sender does the same when it has no WiFi, so we always meet)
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
      statSum += b;
      if (statCount < 65000)
        statCount++;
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
//  Screen
// =====================================================
void showMsg(const char *a, const char *b = "", const char *c = "")
{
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

void drawScreen()
{
  // the whole screen flashes while the alert is on
  static bool inverted = false;
  bool wantInvert = alertOn && ((millis() / 500) % 2 == 0);
  if (wantInvert != inverted)
  {
    display.invertDisplay(wantInvert);
    inverted = wantInvert;
  }

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // top line: sender link and wifi
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print(linked() ? "TX:OK" : "TX:--");
  display.setCursor(42, 0);
  display.print(wifiOk ? "WiFi:OK" : "WiFi:--");

  bool ok = linked() && rxValid;

  if (ok)
  {
    display.setTextSize(3);
    display.setCursor(0, 14);
    display.print((int)rxBpm);
    display.setTextSize(2);
    display.setCursor(60, 20);
    display.print("BPM");

    if (alertOn)
    {
      display.setTextSize(1);
      display.setCursor(100, 30);
      display.print(rxBpm < BPM_LOW ? "LOW" : "HIGH");
    }
  }
  else if (linked())
  {
    display.setTextSize(1);
    display.setCursor(0, 16);
    display.print("Sender is on.");
    display.setCursor(0, 28);
    display.print("Waiting for a finger");
  }
  else
  {
    display.setTextSize(1);
    display.setCursor(0, 16);
    display.print("Looking for sender");
    display.setCursor(0, 28);
    if (wifiOk)
      display.print("listening...");
    else
    {
      display.print("channel ");
      display.print(channel);
    }
  }

  // bottom part: lowest / average / highest BPM of this measurement
  display.drawFastHLine(0, 42, 128, SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 46);
  if (statCount > 0)
  {
    display.printf("min %d  avg %d", statMin, (int)(statSum / statCount));
    display.setCursor(0, 56);
    display.printf("max %d  (%us)", statMax, (unsigned)statCount);
  }
  else
  {
    display.print("no data yet");
  }

  display.display();
}

// =====================================================
//  setup and loop
// =====================================================
void setup()
{
  Serial.begin(115200);

  pinMode(PIN_LED_R, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);

  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C))
    Serial.println("OLED not found");
  showMsg("Receiver starting...");

  // WiFi (wait up to 8 s)
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // keep the radio listening so we don't miss packets
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);

  showMsg("Searching WiFi:", WIFI_SSID, "please wait...");
  wifiBegin();
  while (millis() - wifiStart < 8000 && WiFi.status() != WL_CONNECTED)
    delay(100);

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
  if (!wifiOk)
    esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);

  Serial.print("Receiver MAC: ");
  Serial.println(WiFi.macAddress());
}

void loop()
{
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
