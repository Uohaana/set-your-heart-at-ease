/*
  RECEIVER TEST - ESP32 DevKit (ESP32-WROOM)
  Tests every part of the receiver: I2C scan, OLED, red LED, buzzer,
  power button (GPIO5), page button (GPIO12) and WiFi.

  Wiring (same as the main code):
   OLED SSD1306: GND = GND, VDD/VCC = 3V3, SDA = GPIO21, SCK/SCL = GPIO22
   Power button = GPIO5 to GND
   Page button  = GPIO12 to GND
   Passive buzzer + = GPIO13, - = GND
   Red LED + = GPIO26, - -> resistor -> GND

  Libraries: Adafruit GFX, Adafruit SSD1306

  What you should see:
   - at start: OLED text, the screen flashes (inverts) twice, LED on for 1 s, buzzer beeps for 1 s
   - Serial Monitor (115200) lists the I2C devices (0x3C or 0x3D = OLED)
   - hold the POWER button -> red LED turns on
   - hold the PAGE button  -> buzzer beeps
   - the OLED shows the button states and the WiFi status
*/

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#define PIN_SDA 21
#define PIN_SCL 22
#define PIN_BTN 5   // power button
#define PIN_PAGE 12 // page button
#define PIN_BUZZER 13
#define PIN_LED_R 26

const char *WIFI_SSID = "uu";
const char *WIFI_PASS = "12345678";

Adafruit_SSD1306 display(128, 64, &Wire, -1);
bool oledOk = false;
uint8_t oledAddr = 0;
uint32_t lastDraw = 0;

void i2cScan()
{
  Serial.println("--- I2C scan ---");
  int found = 0;
  for (uint8_t a = 1; a < 127; a++)
  {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0)
    {
      Serial.printf("device found at 0x%02X", a);
      if (a == 0x3C || a == 0x3D)
      {
        Serial.print("  (OLED)");
        if (!oledAddr)
          oledAddr = a;
      }
      Serial.println();
      found++;
    }
  }
  if (!found)
    Serial.println("no I2C devices found, check SDA / SCL / power");
}

void msg(const char *a, const char *b = "")
{
  if (!oledOk)
    return;
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println("RECEIVER TEST");
  display.setCursor(0, 20);
  display.println(a);
  display.setCursor(0, 32);
  display.println(b);
  display.display();
}

void setup()
{
  Serial.begin(115200);
  delay(500);
  Serial.println("=== RECEIVER TEST ===");

  pinMode(PIN_LED_R, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_BTN, INPUT_PULLUP);
  pinMode(PIN_PAGE, INPUT_PULLUP);
  digitalWrite(PIN_LED_R, LOW);
  digitalWrite(PIN_BUZZER, LOW);

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);
  i2cScan();

  if (!oledAddr)
  {
    Serial.println("OLED: NOT FOUND, trying 0x3C anyway");
    oledAddr = 0x3C;
  }
  oledOk = display.begin(SSD1306_SWITCHCAPVCC, oledAddr);
  Serial.println(oledOk ? "OLED: OK" : "OLED: init failed");
  msg("OLED OK");
  delay(1000);

  // screen flash test (this is how the alert flashes the screen)
  Serial.println("Screen flash test: inverting twice");
  for (int i = 0; i < 2; i++)
  {
    display.invertDisplay(true);
    delay(300);
    display.invertDisplay(false);
    delay(300);
  }

  // LED test
  Serial.println("LED test: on for 1 s");
  msg("LED on...");
  digitalWrite(PIN_LED_R, HIGH);
  delay(1000);
  digitalWrite(PIN_LED_R, LOW);

  // buzzer test
  Serial.println("Buzzer test: beeping for 1 s");
  msg("Buzzer beeps...");
  tone(PIN_BUZZER, 2500);
  delay(1000);
  noTone(PIN_BUZZER);

  // WiFi (does not block)
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("WiFi: connecting to %s\n", WIFI_SSID);
}

void loop()
{
  bool pwrDown = digitalRead(PIN_BTN) == LOW;
  bool pageDown = digitalRead(PIN_PAGE) == LOW;

  // power button lights the LED, page button beeps the buzzer
  digitalWrite(PIN_LED_R, pwrDown ? HIGH : LOW);
  if (pageDown)
    tone(PIN_BUZZER, 2500);
  else
    noTone(PIN_BUZZER);

  if (millis() - lastDraw >= 200)
  {
    lastDraw = millis();
    bool wifiOk = WiFi.status() == WL_CONNECTED;

    if (oledOk)
    {
      display.clearDisplay();
      display.setTextSize(1);
      display.setTextColor(SSD1306_WHITE);
      display.setCursor(0, 0);
      display.println("RECEIVER TEST");
      display.setCursor(0, 16);
      display.printf("PWR button:  %s", pwrDown ? "DOWN" : "up");
      display.setCursor(0, 28);
      display.printf("PAGE button: %s", pageDown ? "DOWN" : "up");
      display.setCursor(0, 44);
      if (wifiOk)
        display.printf("WiFi OK  ch %d", WiFi.channel());
      else
        display.print("WiFi: --");
      display.display();
    }

    static uint32_t lastSerial = 0;
    if (millis() - lastSerial >= 1000)
    {
      lastSerial = millis();
      Serial.printf("pwr=%d page=%d wifi=%d\n", pwrDown, pageDown, wifiOk);
    }
  }
}
