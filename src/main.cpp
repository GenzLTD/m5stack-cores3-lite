#include <Arduino.h>
#include <M5Unified.h>

// M5Stack CoreS3-Lite V1B blink / display sanity test
// Board: ESP32-S3, ILI9342E 2.0" 320x240 touch IPS
// Verifies: toolchain, PSRAM, M5Unified, display, USB CDC

static uint32_t lastToggle = 0;
static bool ledOn = false;
static uint32_t frame = 0;

void setup()
{
    auto cfg = M5.config();
    cfg.clear_display = true;
    M5.begin(cfg);

    M5.Display.setTextSize(2);
    M5.Display.fillScreen(BLACK);
    M5.Display.setTextColor(GREEN);
    M5.Display.setCursor(20, 40);
    M5.Display.println("CoreS3-Lite V1B");
    M5.Display.println("PlatformIO OK");

    Serial.begin(115200);
    Serial.println("CoreS3-Lite V1B: setup done");
}

void loop()
{
    M5.update();

    if (millis() - lastToggle >= 500)
    {
        lastToggle = millis();
        ledOn = !ledOn;
        if (ledOn)
        {
            M5.Display.fillRect(20, 100, 280, 40, GREEN);
        }
        else
        {
            M5.Display.fillRect(20, 100, 280, 40, BLACK);
        }
        Serial.printf("blink #%lu\n", ++frame);
    }
    delay(10);
}
