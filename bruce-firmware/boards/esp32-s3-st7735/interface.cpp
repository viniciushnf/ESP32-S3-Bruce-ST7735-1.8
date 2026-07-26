//   Developed by ViniciusHNF
//   GitHub Repository: https://github.com/viniciushnf/ESP32-S3-Bruce-ST7735-1.8
//   Modified for Pro Joystick Control & Stable Sleep Mode
//   + Fix: reset EscPress/DownPress in Main Menu context
//   + Fix: persist joystick calibration (centerX/centerY) in NVS

#include "../src/modules/others/battery_information.h"
#include "core/powerSave.h"
#include "core/utils.h"
#include <Arduino.h>
#include <Preferences.h>

// ======================================================
//          SETTINGS
// ======================================================
static int centerX = 2048;
static int centerY = 2048;
const int deadzone = 400;                   // Dead zone
const unsigned long readDelay = 20;         // Time between readings
const unsigned long firstRepeatDelay = 400; // Delay for the first repeated press
const unsigned long repeatDelay = 180;      // Delay between repeated presses
const unsigned long debounceDelay = 50;     // Debounce button

// ======================================================
//          NVS (calibration storage)
// ======================================================
static Preferences joyPrefs;
constexpr const char *NVS_NAMESPACE = "joycal";
constexpr const char *NVS_KEY_X = "centerX";
constexpr const char *NVS_KEY_Y = "centerY";

// ======================================================
//          PINS
// ======================================================
#ifndef SEL_BTN
#define SEL_BTN 14
#endif
#ifndef JOY_X
#define JOY_X 12
#endif
#ifndef JOY_Y
#define JOY_Y 13
#endif
#ifndef TFT_BL
#define TFT_BL 4
#endif

// ======================================================
//          FLAGS
// ======================================================
volatile bool upPress_flag = false;
volatile bool downPress_flag = false;
volatile bool leftPress_flag = false;
volatile bool rightPress_flag = false;
volatile bool slPress_flag = false;

// ======================================================
//          JOYSTICK CONTROLLER
// ======================================================
enum JoyDirection { JOY_NONE, JOY_LEFT, JOY_RIGHT, JOY_UP, JOY_DOWN };
JoyDirection currentDirection = JOY_NONE;
unsigned long lastReadTime = 0;
unsigned long lastMoveTime = 0;
bool firstRepeat = true;

// ======================================================
// BUTTON CONTROL
// ======================================================
bool lastButtonReading = HIGH;
bool stableButtonState = HIGH;
unsigned long lastDebounceTime = 0;

// ======================================================
// CALIBRATION HELPERS
// ======================================================
void performCalibration() {
    long sumX = 0, sumY = 0;
    for (int i = 0; i < 20; i++) {
        sumX += analogRead(JOY_X);
        sumY += analogRead(JOY_Y);
        delay(10);
    }
    centerX = sumX / 20;
    centerY = sumY / 20;

    // Save the freshly measured center to NVS so we don't have to
    // recalibrate on every boot.
    joyPrefs.begin(NVS_NAMESPACE, false); // read/write mode
    joyPrefs.putInt(NVS_KEY_X, centerX);
    joyPrefs.putInt(NVS_KEY_Y, centerY);
    joyPrefs.end();
}

// Call this from the menu (e.g. a "Recalibrate Joystick" option) any time
// the stick appears to drift.
void recalibrateJoystick() { performCalibration(); }

// ======================================================
// SETUP GPIO & AUTO-CALIBRATE (NVS-aware)
// ======================================================
void _setup_gpio() {
    pinMode(SEL_BTN, INPUT_PULLUP); // button
    pinMode(JOY_X, INPUT);          // Analog X
    pinMode(JOY_Y, INPUT);          // Analog Y

    analogReadResolution(12);
    analogSetPinAttenuation(JOY_X, ADC_11db);
    analogSetPinAttenuation(JOY_Y, ADC_11db);

    pinMode(TFT_BL, OUTPUT);
    digitalWrite(TFT_BL, HIGH);

    bruceConfig.colorInverted = 0;
    bruceConfigPins.rotation = 1;

    // --- Load calibration from NVS if we have one, otherwise measure it ---
    joyPrefs.begin(NVS_NAMESPACE, true); // read-only mode
    bool hasSavedCal = joyPrefs.isKey(NVS_KEY_X) && joyPrefs.isKey(NVS_KEY_Y);
    if (hasSavedCal) {
        centerX = joyPrefs.getInt(NVS_KEY_X, 2048);
        centerY = joyPrefs.getInt(NVS_KEY_Y, 2048);
    }
    joyPrefs.end();

    if (!hasSavedCal) { performCalibration(); }
}

void _post_setup_gpio() {}

// ======================================================
//          BATTERY & SCREEN
// ======================================================
int getBattery() { return Battery_information::getBatteryPercentage(); }
void _setBrightness(uint8_t brightval) { analogWrite(TFT_BL, brightval); }

// ======================================================
//          ADC Smoothed Reading
// ======================================================
int smoothAnalogRead(uint8_t pin) {
    long total = 0;
    for (int i = 0; i < 4; i++) { total += analogRead(pin); }
    return total / 4;
}

// ======================================================
//          Joystick Direction Detection
// ======================================================
JoyDirection readJoystickDirection() {
    int x = smoothAnalogRead(JOY_X);
    int y = smoothAnalogRead(JOY_Y);

    if (x < centerX - deadzone) { return JOY_RIGHT; }
    if (x > centerX + deadzone) { return JOY_LEFT; }
    if (y < centerY - deadzone) { return JOY_UP; }
    if (y > centerY + deadzone) { return JOY_DOWN; }
    return JOY_NONE;
}

// ======================================================
//          GENERATE EVENT
// ======================================================
void triggerDirectionEvent(JoyDirection dir) {
    switch (dir) {
        case JOY_UP: upPress_flag = true; break;
        case JOY_DOWN: downPress_flag = true; break;
        case JOY_LEFT: leftPress_flag = true; break;
        case JOY_RIGHT: rightPress_flag = true; break;
        default: break;
    }
}

// Fix #2: explicitly reset EscPress/DownPress in the Main Menu branch so
// stale true values from a previous submenu context can't leak through
// and trigger an unintended back/down action.
void joystickMap() {
    if (menuOptionLabel == "Main Menu") {
        PrevPress = leftPress_flag;
        NextPress = rightPress_flag;
        EscPress = false;
        DownPress = false;
    } else {
        PrevPress = upPress_flag;
        NextPress = downPress_flag;
        EscPress = leftPress_flag;
        DownPress = rightPress_flag;
    }
}

// ======================================================
//          INPUT HANDLER (FIXED & OPTIMIZED)
// ======================================================
void InputHandler(void) {
    unsigned long now = millis();

    // 1. Debounce the select button (SEL_BTN), which is used to wake the device from sleep or trigger an
    // event when awake.
    bool reading = digitalRead(SEL_BTN);
    if (reading != lastButtonReading) { lastDebounceTime = now; }

    if ((now - lastDebounceTime) > debounceDelay) {
        if (reading != stableButtonState) {
            stableButtonState = reading;
            if (stableButtonState == LOW) {
                if (isSleeping) {
                    // if the firmware in the sleep mode the sw (select button) will wake up the device
                    sleepModeOff();
                    previousMillis = now;
                    delay(200);
                } else {
                    // if it already awake the sw (select button) will trigger the event
                    slPress_flag = true;
                }
            }
        }
    }
    lastButtonReading = reading;

    // 2. this code make the joystick not working when the device is in sleep mode
    if (isSleeping) return;

    // 3. it is a filter to avoid reading the joystick too fast, which can cause instability in the readings
    if (now - lastReadTime < readDelay) { return; }
    lastReadTime = now;

    JoyDirection newDirection = readJoystickDirection();

    if (newDirection != currentDirection) {
        currentDirection = newDirection;
        lastMoveTime = now;
        firstRepeat = true;

        if (newDirection != JOY_NONE) {
            triggerDirectionEvent(newDirection);
            previousMillis =
                now; // update the previousMillis to the current time when a new direction is detected
        }
    } else if (newDirection != JOY_NONE) {
        // If the joystick is held in a direction, we want to trigger repeated events after the initial delay.
        unsigned long currentDelay = firstRepeat ? firstRepeatDelay : repeatDelay;

        if (now - lastMoveTime >= currentDelay) {
            lastMoveTime = now;
            firstRepeat = false;
            triggerDirectionEvent(newDirection);
            previousMillis = now;
        }
    }

    // ==================================================
    //          EVENT SUBMISSION
    // ==================================================
    if (upPress_flag || downPress_flag || leftPress_flag || rightPress_flag || slPress_flag) {
        AnyKeyPress = true;
        joystickMap();
        SelPress = slPress_flag;

        // Reset the flags after processing the events to avoid repeated triggers
        upPress_flag = false;
        downPress_flag = false;
        leftPress_flag = false;
        rightPress_flag = false;
        slPress_flag = false;
    }
}

// ======================================================
// POWER
// ======================================================
void powerOff() {}
void checkReboot() {}
