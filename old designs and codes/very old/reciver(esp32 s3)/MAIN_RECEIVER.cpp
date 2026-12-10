/*
  Heart rate bracelet - receiver side
  Board: ESP32-S3, SSD1306 OLED, green LED, red LED, buzzer, power button

  What it does:
   - joins the WiFi called "uu" (same one as the sender)
   - waits for the sender bracelet and answers it over ESP-NOW
   - shows the heart rate it receives on the OLED
   - BPM from 55 to 120 = green LED
   - BPM under 55 or over 120 = red LED + buzzer

  Wiring (from the receiver wiring diagram):
   OLED: SDA = GPIO8, SCK = GPIO9, VDD = 3V3, GND = GND
   Buzzer = GPIO1
   Red LED = GPIO2 (with a 220 ohm resistor to GND)
   Green LED = GPIO5 (with a 220 ohm resistor to GND)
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
#define PIN_SDA 8
#define PIN_SCL 9
#define PIN_BUZZER 1
#define PIN_LED_R 2
#define PIN_LED_G 5
#define PIN_BTN 4

// alert settings (same as the sender)
#define BPM_LOW 55
#define BPM_HIGH 120
#define ALERT_ON_MS 2000 // must stay out of range for 2 s before we alert
#define ALERT_HYST 2     // must come back 2 BPM inside the range before the alert stops
#define BUZZER_PASSIVE 1 // 1 = passive buzzer (needs a tone), 0 = active buzzer
#define BUZZER_FREQ 2500 // tone frequency for a passive buzzer, in Hz

#define DEBOUNCE_MS 40 // button must be held this long to count as a press

#define DATA_TIMEOUT_MS 3000 // no data for 3 s = sender lost

// wifi
const char *WIFI_SSID = "uu";
const char *WIFI_PASS = "12345678";

// the message format, must be exactly the same as in the sender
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
  uint8_t valid; // 1 = finger is on the sender's sensor and the BPM is real
  uint8_t seq;
} Packet;

Adafruit_SSD1306 display(128, 64, &Wire, -1);

// wifi state
bool wifiOk = false;
bool wifiConnecting = false;
uint32_t wifiStart = 0;
uint32_t wifiLastTry = 0;

// data coming from the sender (filled in the ESP-NOW callback)
uint8_t senderMac[6] = {0};
volatile bool ackPending = false;
volatile bool gotData = false;
volatile uint32_t lastData = 0;
volatile uint8_t rxBpm = 0;
volatile uint8_t rxValid = 0;

uint8_t seqNo = 0;
uint32_t lastDraw = 0;

// alert state
bool alertOn = false;
uint32_t outSince = 0;

bool senderLinked();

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

// retries every 60 s, but only while we are not receiving data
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

  if (!senderLinked() && millis() - wifiLastTry > 60000)
    wifiBegin();
}

// =====================================================
//  ESP-NOW
// =====================================================
// true while data keeps arriving
bool senderLinked()
{
  return gotData && (millis() - lastData < DATA_TIMEOUT_MS);
}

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

  if (p->type == PKT_REQ)
  {
    // the sender is looking for us
    memcpy(senderMac, mac, 6);
    ackPending = true;
  }
  else if (p->type == PKT_DATA)
  {
    // heart rate arrived
    memcpy(senderMac, mac, 6);
    rxBpm = p->bpm;
    rxValid = p->valid;
    lastData = millis();
    gotData = true;
    ackPending = true; // the sender needs an answer to every message
  }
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

// answer the sender ("I'm here"). Done in loop(), not inside the callback
void ackService()
{
  if (!ackPending)
    return;
  ackPending = false;

  uint8_t mac[6];
  memcpy(mac, senderMac, 6);
  addPeer(mac);

  Packet p = {MAGIC, PKT_ACK, 0, 0, seqNo++};
  esp_now_send(mac, (uint8_t *)&p, sizeof(p));
}

// =====================================================
//  Alert (red LED + buzzer)
// =====================================================
void buzzerSet(bool on)
{
  static bool state = false;
  if (on == state)
    return; // nothing to change
  state = on;
#if BUZZER_PASSIVE
  if (on)
    tone(PIN_BUZZER, BUZZER_FREQ);
  else
    noTone(PIN_BUZZER);
#else
  digitalWrite(PIN_BUZZER, on ? HIGH : LOW);
#endif
}

void alertService()
{
  // sender lost or no finger on it: everything off
  if (!senderLinked() || !rxValid)
  {
    alertOn = false;
    outSince = 0;
    digitalWrite(PIN_LED_G, LOW);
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
    digitalWrite(PIN_LED_G, LOW);
    digitalWrite(PIN_LED_R, HIGH);
    buzzerSet((millis() / 250) % 2 == 0); // beep on/off every 250 ms
  }
  else
  {
    digitalWrite(PIN_LED_G, HIGH); // heart rate is normal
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
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // top line
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("RECEIVER");
  display.setCursor(66, 0);
  display.print(wifiOk ? "WiFi:uu OK" : "WiFi: --");

  if (senderLinked() && rxValid)
  {
    // big BPM number
    display.setTextSize(4);
    display.setCursor(4, 16);
    display.print((int)rxBpm);
    display.setTextSize(2);
    display.setCursor(92, 32);
    display.print("BPM");

    if (alertOn)
    {
      display.setTextSize(1);
      display.setCursor(86, 16);
      display.print(rxBpm < BPM_LOW ? "LOW" : "HIGH");
    }
  }
  else if (senderLinked())
  {
    // sender is connected but has no reading yet
    display.setTextSize(1);
    display.setCursor(0, 24);
    display.print("No heart rate yet");
    display.setCursor(0, 36);
    display.print("finger on sender?");
  }
  else
  {
    display.setTextSize(1);
    display.setCursor(0, 24);
    display.print("Waiting for the");
    display.setCursor(0, 36);
    display.print("sender bracelet...");
  }

  // bottom line
  display.setTextSize(1);
  display.setCursor(0, 56);
  display.print(senderLinked() ? "Sender: linked" : "Sender: not found");

  display.display();
}

// =====================================================
//  Power button (press = off, press again = on)
//  "Off" is really deep sleep, the button wakes it up.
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
  // make sure the LEDs and buzzer stay off while sleeping
  buzzerSet(false);
  pinMode(PIN_LED_R, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  pinMode(PIN_LED_G, OUTPUT);
  digitalWrite(PIN_LED_G, LOW);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  gpio_hold_en((gpio_num_t)PIN_LED_R);
  gpio_hold_en((gpio_num_t)PIN_LED_G);
  gpio_hold_en((gpio_num_t)PIN_BUZZER);

  // the button wakes us up when it pulls GPIO4 low
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BTN, 0);
  rtc_gpio_init((gpio_num_t)PIN_BTN);
  rtc_gpio_set_direction((gpio_num_t)PIN_BTN, RTC_GPIO_MODE_INPUT_ONLY);
  rtc_gpio_pulldown_dis((gpio_num_t)PIN_BTN);
  rtc_gpio_pullup_en((gpio_num_t)PIN_BTN);

  esp_deep_sleep_start();
}

void powerOff()
{
  showMsg("Turning off...", "click to turn on");
  delay(600);
  waitRelease(); // if still held, it would wake up right away

  display.clearDisplay();
  display.display();
  display.ssd1306_command(SSD1306_DISPLAYOFF);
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
  gpio_hold_dis((gpio_num_t)PIN_LED_R);
  gpio_hold_dis((gpio_num_t)PIN_LED_G);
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
//  setup and loop
// =====================================================
void setup()
{
  powerOnCheck();
  Serial.begin(115200);

  pinMode(PIN_LED_R, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  pinMode(PIN_LED_G, OUTPUT);
  digitalWrite(PIN_LED_G, LOW);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);

  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C))
    Serial.println("OLED not found");
  showMsg("Receiver starting...");

  // WiFi (wait up to 8 s)
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // keep the radio listening so we don't miss messages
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

  // no WiFi: stay on channel 1, the sender hops through all channels and will find us
  if (!wifiOk)
    esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE);

  // ESP-NOW
  if (esp_now_init() != ESP_OK)
  {
    showMsg("ESP-NOW failed");
    delay(2000);
    ESP.restart();
  }
  esp_now_register_recv_cb(onRecv);

  Serial.print("Receiver MAC: ");
  Serial.println(WiFi.macAddress());
}

void loop()
{
  powerButtonService();
  ackService();
  wifiService();
  alertService();

  if (millis() - lastDraw >= 250)
  {
    drawScreen();
    lastDraw = millis();
  }
}