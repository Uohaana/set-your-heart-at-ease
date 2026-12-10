/*
  Combined hardware test - receiver bracelet
  Board: ESP32 DevKit (ESP32-WROOM)

  Wiring:
   LCD (I2C): GND = GND, VCC = 5V/VIN (or 3V3), SDA = GPIO21, SCL = GPIO22
   Power button = GPIO5 to GND
   Page button  = GPIO12 to GND
   Passive buzzer + = GPIO25, - = GND
   Red LED + = GPIO26, LED - -> resistor -> GND

  What it does:
   1. Scans the I2C bus (results on the Serial Monitor, 115200)
   2. Shows "Hello! LCD works" on the screen
   3. Self test: LED on, two beeps, backlight blink
   4. Loop:
       line 1: Hello + seconds counter
       line 2: live state of the power button and the page button
       hold the power button = red LED on
       hold the page button  = buzzer sounds
*/

#include <Arduino.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

#define PIN_SDA 21
#define PIN_SCL 22
#define PIN_BTN 5
#define PIN_PAGE 12
#define PIN_BUZZER 25
#define PIN_LED_R 26

LiquidCrystal_I2C *lcd = nullptr;

// write one line, padded to 16 characters
void lcdLine(uint8_t row, const char *text)
{
  char buf[17];
  snprintf(buf, sizeof(buf), "%-16.16s", text);
  lcd->setCursor(0, row);
  lcd->print(buf);
}

// scan the I2C bus, return the first device address found
uint8_t scanI2C()
{
  uint8_t first = 0;
  Serial.println("Scanning I2C bus...");
  for (uint8_t a = 1; a < 127; a++)
  {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0)
    {
      Serial.printf("  device found at 0x%02X\n", a);
      if (!first)
        first = a;
    }
  }
  if (!first)
  {
    Serial.println("  No I2C device found! Check SDA, SCL, VCC and GND.");
    first = 0x27;
  }
  return first;
}

void setup()
{
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== Combined hardware test ===");

  pinMode(PIN_BTN, INPUT_PULLUP);
  pinMode(PIN_PAGE, INPUT_PULLUP);
  pinMode(PIN_LED_R, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_LED_R, LOW);
  digitalWrite(PIN_BUZZER, LOW);

  Wire.begin(PIN_SDA, PIN_SCL);
  uint8_t addr = scanI2C();
  Serial.printf("Using LCD address 0x%02X\n", addr);

  lcd = new LiquidCrystal_I2C(addr, 16, 2);
  lcd->init();
  lcd->backlight();
  lcd->clear();

  // --- show something on the screen ---
  lcdLine(0, "Hello!");
  lcdLine(1, "LCD works :)");
  Serial.println("Text shown on the LCD");
  delay(1500);

  // --- self test ---
  lcdLine(0, "Testing LED...");
  lcdLine(1, "");
  Serial.println("LED on");
  digitalWrite(PIN_LED_R, HIGH);
  delay(1000);
  digitalWrite(PIN_LED_R, LOW);

  lcdLine(0, "Testing buzzer..");
  Serial.println("Buzzer beep");
  tone(PIN_BUZZER, 2500);
  delay(400);
  noTone(PIN_BUZZER);
  delay(200);
  tone(PIN_BUZZER, 1500);
  delay(400);
  noTone(PIN_BUZZER);

  lcdLine(0, "Backlight blink");
  Serial.println("Backlight blink");
  for (int i = 0; i < 3; i++)
  {
    lcd->noBacklight();
    delay(250);
    lcd->backlight();
    delay(250);
  }

  lcd->clear();
  Serial.println("Self test done. Press the buttons now.");
}

void loop()
{
  static bool lastPower = false;
  static bool lastPage = false;
  static bool buzzing = false;
  static uint32_t lastDraw = 0;

  bool power = digitalRead(PIN_BTN) == LOW;
  bool page = digitalRead(PIN_PAGE) == LOW;

  // LED follows the power button
  digitalWrite(PIN_LED_R, power ? HIGH : LOW);

  // buzzer follows the page button
  if (page && !buzzing)
  {
    tone(PIN_BUZZER, 2500);
    buzzing = true;
  }
  else if (!page && buzzing)
  {
    noTone(PIN_BUZZER);
    buzzing = false;
  }

  // print changes on the Serial Monitor
  if (power != lastPower)
  {
    Serial.printf("Power button (GPIO%d): %s\n", PIN_BTN, power ? "PRESSED" : "released");
    lastPower = power;
  }
  if (page != lastPage)
  {
    Serial.printf("Page button (GPIO%d): %s\n", PIN_PAGE, page ? "PRESSED" : "released");
    lastPage = page;
  }

  // update the LCD
  if (millis() - lastDraw >= 100)
  {
    lastDraw = millis();
    char l1[24], l2[24];
    snprintf(l1, sizeof(l1), "Hello!  t=%lus", (unsigned long)(millis() / 1000));
    snprintf(l2, sizeof(l2), "Pwr:%s Page:%s", power ? "ON " : "-- ", page ? "ON" : "--");
    lcdLine(0, l1);
    lcdLine(1, l2);
  }
}
