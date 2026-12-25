/*
  SENDER TEST - ESP32-S3 N16R8
  Tests every part of the sender: I2C scan, OLED, MAX30102, red LED, buzzer,
  power button (GPIO12), page button (GPIO5) and WiFi.

  Wiring (same as the main code):
   OLED:     VDD = 3V3, GND = GND, SDA = GPIO4, SCK = GPIO6
   MAX30102: VIN = 3V3, GND = GND, SDA = GPIO4, SCL = GPIO6
   Buzzer + = GPIO13, - = GND
   Red LED + = GPIO10, - -> resistor -> GND
   Power button = GPIO12 to GND
   Page button  = GPIO5 to GND

  Libraries: Adafruit GFX, Adafruit SSD1306, SparkFun MAX3010x

  What you should see:
   - at start: LED on for 1 s, then buzzer beeps for 1 s
   - Serial Monitor (115200) lists the I2C devices (0x3C = OLED, 0x57 = MAX30102)
   - OLED shows live values
   - hold the POWER button  -> red LED turns on
   - hold the PAGE button   -> buzzer beeps
   - put a finger on the MAX30102 -> IR goes above 50000 and "Finger: YES"
*/

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <MAX30105.h>

#define PIN_SDA 4
#define PIN_SCL 6
#define PIN_BUZZER 13
#define PIN_LED_R 10
#define PIN_BTN 12  // power button
#define PIN_PAGE 5  // page button

const char *WIFI_SSID = "uu";
const char *WIFI_PASS = "12345678";

Adafruit_SSD1306 display(128, 64, &Wire, -1);
MAX30105 sensor;

bool oledOk = false;
bool maxOk = false;
uint32_t irVal = 0;
uint32_t redVal = 0;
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
      if (a == 0x3C)
        Serial.print("  (OLED)");
      if (a == 0x57)
        Serial.print("  (MAX30102)");
      Serial.println();
      found++;
    }
  }
  if (!found)
    Serial.println("no I2C devices found, check SDA / SCL / power");
}

void setup()
{
  Serial.begin(115200);
  delay(500);
  Serial.println("=== SENDER TEST ===");

  pinMode(PIN_LED_R, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_BTN, INPUT_PULLUP);
  pinMode(PIN_PAGE, INPUT_PULLUP);
  digitalWrite(PIN_LED_R, LOW);
  digitalWrite(PIN_BUZZER, LOW);

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);
  i2cScan();

  // OLED
  oledOk = display.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  Serial.println(oledOk ? "OLED: OK" : "OLED: NOT FOUND");
  if (oledOk)
  {
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(0, 0);
    display.println("SENDER TEST");
    display.println("LED on...");
    display.display();
  }

  // LED test
  Serial.println("LED test: on for 1 s");
  digitalWrite(PIN_LED_R, HIGH);
  delay(1000);
  digitalWrite(PIN_LED_R, LOW);

  // buzzer test
  Serial.println("Buzzer test: beeping for 1 s");
  if (oledOk)
  {
    display.println("Buzzer beeps...");
    display.display();
  }
  tone(PIN_BUZZER, 2500);
  delay(1000);
  noTone(PIN_BUZZER);

  // MAX30102
  maxOk = sensor.begin(Wire, I2C_SPEED_FAST);
  if (maxOk)
  {
    sensor.setup(60, 4, 2, 200, 411, 4096); // brightness, avg, mode (red+IR), rate, pulse width, range
    Serial.println("MAX30102: OK");
  }
  else
  {
    Serial.println("MAX30102: NOT FOUND (check VIN = 3V3, GND, SDA = GPIO4, SCL = GPIO6)");
  }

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

  // read the newest MAX30102 sample
  if (maxOk)
  {
    sensor.check();
    while (sensor.available())
    {
      redVal = sensor.getFIFORed();
      irVal = sensor.getFIFOIR();
      sensor.nextSample();
    }
  }

  if (millis() - lastDraw >= 200)
  {
    lastDraw = millis();
    bool finger = maxOk && irVal > 50000;
    bool wifiOk = WiFi.status() == WL_CONNECTED;

    if (oledOk)
    {
      display.clearDisplay();
      display.setTextSize(1);
      display.setCursor(0, 0);
      display.print("OLED:OK MAX:");
      display.print(maxOk ? "OK" : "--");
      display.setCursor(0, 11);
      display.printf("IR  %lu", (unsigned long)irVal);
      display.setCursor(0, 21);
      display.printf("RED %lu", (unsigned long)redVal);
      display.setCursor(0, 31);
      display.printf("Finger: %s", finger ? "YES" : "no");
      display.setCursor(0, 41);
      display.printf("PWR:%s PAGE:%s", pwrDown ? "DOWN" : "up", pageDown ? "DOWN" : "up");
      display.setCursor(0, 53);
      if (wifiOk)
        display.printf("WiFi OK ch%d", WiFi.channel());
      else
        display.print("WiFi: --");
      display.display();
    }

    static uint32_t lastSerial = 0;
    if (millis() - lastSerial >= 1000)
    {
      lastSerial = millis();
      Serial.printf("IR=%lu RED=%lu finger=%d pwr=%d page=%d wifi=%d\n",
                    (unsigned long)irVal, (unsigned long)redVal, finger,
                    pwrDown, pageDown, wifiOk);
    }
  }
}
