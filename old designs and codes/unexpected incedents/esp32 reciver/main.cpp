/*
  Heart rate bracelet - receiver side
  Board: ESP32 DevKit (ESP32-WROOM), SSD1306 OLED 128x64 (I2C), 2 buttons, red LED, buzzer

  What it does:
   - listens for the sender bracelet over ESP-NOW and answers it, so the sender knows
     the receiver is there
   - the OLED shows the heart rate the sender measures (big number)
   - the lower part shows min/max, average, link status or the heart rhythm (change with the page button)
   - if the BPM is under 55 or over 120: red LED, beeping buzzer and the screen flashes (inverts)
   - also joins the WiFi called "uu" (the same one as the sender), so both bracelets
     are on the same radio channel and ESP-NOW works
   - power button: press once = off, press again = on

  Wiring:
   OLED SSD1306: GND = GND, VDD/VCC = 3V3, SDA = GPIO21, SCK/SCL = GPIO22
   Power button = GPIO5 to GND
   Page button  = GPIO12 to GND
   Passive buzzer + = GPIO13, - = GND
   Red LED + = GPIO26, LED - -> resistor -> GND
     (NOT GPIO34: that pin can only read, it cannot drive an LED)

  Libraries: Adafruit GFX, Adafruit SSD1306
  PlatformIO board: esp32dev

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
#define PIN_SDA 21
#define PIN_SCL 22
#define PIN_BTN 5   // power button
#define PIN_PAGE 12 // page button
#define PIN_BUZZER 13
#define PIN_LED_R 26

// alert settings (same as the sender)
#define BPM_LOW 55       // under this = alert
#define BPM_HIGH 120     // over this = alert
#define ALERT_ON_MS 2000 // must stay out of range for 2 s before we alert
#define ALERT_HYST 2     // must come back 2 BPM inside the range before the alert stops
#define BUZZER_FREQ 2500 // passive buzzer tone in Hz

#define LINK_TIMEOUT_MS 4000 // no packet for 4 s = sender is gone
#define DEBOUNCE_MS 40       // button must be held this long to count as a press
#define NUM_PAGES 4          // 0 min/max, 1 average, 2 link status, 3 rhythm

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
  uint8_t rhythm; // 0 = not known, 1 = regular, 2 = irregular
} Packet;

Adafruit_SSD1306 display(128, 64, &Wire, -1);
bool oledOk = false;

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
volatile uint8_t rxRhythm = 0;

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
// most SSD1306 modules use address 0x3C, some use 0x3D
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

void showMsg(const char *a, const char *b = "")
{
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println(a);
  display.setCursor(0, 20);
  display.println(b);
  display.display();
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
    rxRhythm = rxValid ? p->rhythm : 0;
  }
  else
  {
    rxValid = false; // the sender is still searching for us
    rxRhythm = 0;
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
      Packet p = {MAGIC, PKT_ACK, 0, 0, seqNo++, 0};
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
  // the screen flashes (inverts) while the alert is on
  static bool inverted = false;
  bool wantInv = alertOn && (millis() / 500) % 2 == 0;
  if (wantInv != inverted)
  {
    display.invertDisplay(wantInv);
    inverted = wantInv;
  }

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // status line
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print(linked() ? "TX:OK" : "TX:--");
  display.setCursor(42, 0);
  display.print(wifiOk ? "WiFi:OK" : "WiFi:--");
  char pg[8];
  snprintf(pg, sizeof(pg), "%d/%d", page + 1, NUM_PAGES);
  display.setCursor(104, 0);
  display.print(pg);

  // heart rate
  if (!linked())
  {
    display.setCursor(0, 13);
    display.print("Looking for sender");
  }
  else if (!rxValid)
  {
    display.setCursor(0, 13);
    display.print("Waiting for finger");
  }
  else
  {
    display.setTextSize(3);
    display.setCursor(0, 11);
    display.print((int)rxBpm);
    display.setTextSize(2);
    display.setCursor(60, 17);
    display.print("BPM");
    if (alertOn)
    {
      display.setTextSize(1);
      display.setCursor(100, 24);
      display.print(rxBpm < BPM_LOW ? "LOW" : "HIGH");
    }
  }

  display.drawFastHLine(0, 37, 128, SSD1306_WHITE);

  // lower part: chosen with the page button
  char l1[24] = "";
  char l2[24] = "";
  if (page == 2)
  {
    snprintf(l1, sizeof(l1), "Sender link: %s", linked() ? "OK" : "--");
    if (wifiOk)
      snprintf(l2, sizeof(l2), "WiFi OK  channel %d", (int)WiFi.channel());
    else
      snprintf(l2, sizeof(l2), "WiFi: --");
  }
  else if (page == 3)
  {
    // handled below (big text)
  }
  else if (statCount == 0)
  {
    snprintf(l1, sizeof(l1), "no data yet");
  }
  else if (page == 0)
  {
    snprintf(l1, sizeof(l1), "Min: %d", statMin);
    snprintf(l2, sizeof(l2), "Max: %d", statMax);
  }
  else
  {
    snprintf(l1, sizeof(l1), "Average: %d", (int)(statSum / statCount));
    snprintf(l2, sizeof(l2), "Time: %us", (unsigned)statCount);
  }

  if (page == 3)
  {
    const char *r = "Rhythm --";
    if (linked() && rxValid && rxRhythm == 1)
      r = "Regular";
    else if (linked() && rxValid && rxRhythm == 2)
      r = "Irregular";
    display.setTextSize(2);
    display.setCursor(0, 44);
    display.print(r);
  }
  else
  {
    display.setTextSize(1);
    display.setCursor(0, 42);
    display.print(l1);
    display.setCursor(0, 54);
    display.print(l2);
  }

  display.display();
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

// "Off" is light sleep: GPIO5 cannot wake the ESP32 from deep sleep, but it can from light sleep.
// When the button is pressed again the board restarts.
void powerOff()
{
  alertOn = false;
  buzzerSet(false);
  digitalWrite(PIN_LED_R, LOW);

  display.invertDisplay(false); // an alert flash may have left it inverted
  showMsg("Turning off...", "click to turn on");
  delay(600);
  waitRelease(); // if still held, it would wake up right away

  display.clearDisplay();
  display.display();
  display.ssd1306_command(SSD1306_DISPLAYOFF);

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
  Wire.setClock(400000);
  oledOk = display.begin(SSD1306_SWITCHCAPVCC, findOled());
  if (!oledOk)
    Serial.println("OLED init failed");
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
