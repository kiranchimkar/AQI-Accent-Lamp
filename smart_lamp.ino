#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <FastLED.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <WiFiManager.h>
#include <U8g2lib.h>
#include <Preferences.h>

#include "secrets.h"   // defines OWM_API_KEY


// HARDWARE CONFIGURATION


#define LED_PIN         13
#define NUM_LEDS        15
#define BUTTON_PIN      25   // TTP223 touch switch OUT pin
#define WIFI_RESET_PIN  27

// TTP223 default: output goes HIGH when touched.
// If you bridged the "A" jumper pad (active LOW), set this to false.
#define TOUCH_ACTIVE_HIGH true
const int TOUCH_PRESSED_LEVEL = TOUCH_ACTIVE_HIGH ? HIGH : LOW;

#define BRIGHTNESS_MIN  10
#define BRIGHTNESS_MAX  255

U8G2_SSD1306_128X64_NONAME_F_SW_I2C u8g2(U8G2_R0, 22, 21, U8X8_PIN_NONE);
  
CRGB leds[NUM_LEDS];


// OPENWEATHERMAP CONFIGURATION


const char* API_KEY   = OWM_API_KEY;
// JSCOE Hadapsar, Pune
const char* LATITUDE  = "18.4869";
const char* LONGITUDE = "73.9434";

const unsigned long UPDATE_INTERVAL     = 120000;  // 2 min
const unsigned long DEBOUNCE_DELAY      = 50;
const unsigned long WIFI_RESET_HOLD_MS  = 3000;    // hold button 3 s to reset Wi-Fi

// NOTE: certificate verification is skipped (hobby project). To verify the
// server instead, replace setInsecure() with setCACert(<root CA PEM>).
const bool USE_INSECURE_TLS = true;


// LAMP & ANIMATION MODES


enum LampMode {
  MODE_WEATHER = 0,
  MODE_AQI     = 1,
  MODE_RAINBOW = 2,
  MODE_CUSTOM  = 3,
  MODE_OFF     = 4
};

enum AnimationStyle {
  ANIM_STATIC  = 0,
  ANIM_BREATHE = 1
};

LampMode currentMode = MODE_WEATHER;
AnimationStyle currentAnim = ANIM_BREATHE;


// GLOBALS

WebServer server(80);
Preferences preferences;

CRGB targetColor = CRGB::Blue;
CRGB customColor = CRGB(0, 255, 255);
uint8_t currentBrightness = 120;

unsigned long lastUpdate = 0;
unsigned long lastRainbowUpdate = 0;
unsigned long lastFadeUpdate = 0;

// Background fetch (runs on its own task so the lamp never freezes)
struct FetchResult {
  bool    ok = false;
  LampMode mode = MODE_WEATHER;
  CRGB    color = CRGB::Blue;
  String  title;
  String  status;
  String  metric;
};

SemaphoreHandle_t resultMutex;
FetchResult pendingResult;
volatile bool resultReady    = false;
volatile bool fetchRequested = false;


// FUNCTION DECLARATIONS


void refreshOLED(const String& mode, const String& label, const String& value);
void requestFetch();
void fetchTask(void* param);
void doFetch(LampMode mode);
void applyFetchResult();
void handleAdminPanel();
void handleSetMode();
void handleSetColor();
void handleSetAnim();
void handleSetBrightness();
void handleResetWiFi();
void handleButtonPress();
void handleWiFiResetButton();
void runLightingEngine();
void applyMode(LampMode mode, bool persist = true);
void saveSettings();
void loadSettings();
CRGB hexToCRGB(String hex);


// SETUP


void setup() {
  Serial.begin(115200);
  pinMode(BUTTON_PIN, INPUT);            // TTP223 drives the pin itself
  pinMode(WIFI_RESET_PIN, INPUT_PULLUP); // normal push button to GND

  u8g2.begin();
  u8g2.enableUTF8Print();
  refreshOLED("SMART LAMP", "Initializing", "PLEASE WAIT");

  loadSettings();

  FastLED.addLeds<WS2812B, LED_PIN, GRB>(leds, NUM_LEDS).setCorrection(TypicalLEDStrip);
  FastLED.setBrightness(currentBrightness);
  fill_solid(leds, NUM_LEDS, CRGB::Orange);
  FastLED.show();

  Serial.println();
  Serial.println("================================");
  Serial.println("        SMART LAMP SYSTEM");
  Serial.println("================================");

  // Wi-Fi configuration portal
  WiFi.mode(WIFI_STA);
  WiFiManager wm;
  wm.setConfigPortalTimeout(120);

  Serial.println("Connecting to Wi-Fi...");
  bool connected = wm.autoConnect("Smart-Lamp-Admin");
  bool offlineFallback = false;

  if (!connected) {
    Serial.println("Wi-Fi connection failed. Offline mode active.");
    refreshOLED("OFFLINE MODE", "Rainbow", "ACTIVE");
    currentMode = MODE_RAINBOW;   // temporary: NOT saved to flash
    offlineFallback = true;
  } else {
    Serial.print("ESP32 IP Address: ");
    Serial.println(WiFi.localIP());

    if (!MDNS.begin("smartlamp")) {
      Serial.println("Error setting up MDNS responder!");
    } else {
      Serial.println("mDNS responder started: http://smartlamp.local");
      MDNS.addService("http", "tcp", 80);
    }

    refreshOLED("SYSTEM ONLINE", "Wi-Fi connected", "READY");
    delay(1000);
  }
Serial.println(digitalRead(BUTTON_PIN));
  // Web routes
  server.on("/", HTTP_GET, handleAdminPanel);
  server.on("/setmode", HTTP_GET, handleSetMode);
  server.on("/setcolor", HTTP_GET, handleSetColor);
  server.on("/setanim", HTTP_GET, handleSetAnim);
  server.on("/setbrightness", HTTP_GET, handleSetBrightness);
  server.on("/resetwifi", HTTP_POST, handleResetWiFi);   // POST only
  server.begin();
  Serial.println("Web server started.");

  // Background fetch task
  resultMutex = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(fetchTask, "fetchTask", 12288, nullptr, 1, nullptr, 0);

  // Don't overwrite the user's saved mode with the offline fallback
  applyMode(currentMode, !offlineFallback);
}

// ============================================================
// MAIN LOOP
// ============================================================

void loop() {
  server.handleClient();
  handleButtonPress();
  handleWiFiResetButton();
  applyFetchResult();

  if (WiFi.status() == WL_CONNECTED &&
      (currentMode == MODE_WEATHER || currentMode == MODE_AQI) &&
      millis() - lastUpdate >= UPDATE_INTERVAL) {
    requestFetch();
  }

  runLightingEngine();
  delay(1);
}

// ============================================================
// PREFERENCES (PERSISTENCE)
// ============================================================

void saveSettings() {
  preferences.begin("smart-lamp", false);
  preferences.putUChar("mode", static_cast<uint8_t>(currentMode));
  preferences.putUChar("anim", static_cast<uint8_t>(currentAnim));
  preferences.putUChar("bright", currentBrightness);
  preferences.putUInt("customR", customColor.r);
  preferences.putUInt("customG", customColor.g);
  preferences.putUInt("customB", customColor.b);
  preferences.end();
}

void loadSettings() {
  preferences.begin("smart-lamp", true);
  uint8_t m = preferences.getUChar("mode", MODE_WEATHER);
  uint8_t a = preferences.getUChar("anim", ANIM_BREATHE);
  currentMode = (m <= MODE_OFF) ? static_cast<LampMode>(m) : MODE_WEATHER;
  currentAnim = (a <= ANIM_BREATHE) ? static_cast<AnimationStyle>(a) : ANIM_BREATHE;
  currentBrightness = constrain(preferences.getUChar("bright", 120), BRIGHTNESS_MIN, BRIGHTNESS_MAX);
  customColor.r = preferences.getUInt("customR", 0);
  customColor.g = preferences.getUInt("customG", 255);
  customColor.b = preferences.getUInt("customB", 255);
  preferences.end();
}

// ============================================================
// OLED DISPLAY (plain ASCII text; no emoji)
// ============================================================

void refreshOLED(const String& mode, const String& label, const String& value) {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_unifont_t_symbols);

  u8g2.setCursor(0, 12);
  u8g2.print(mode);

  u8g2.drawHLine(0, 16, 128);

  u8g2.setCursor(0, 34);
  u8g2.print(label);

  u8g2.setCursor(0, 58);
  u8g2.print(value);

  u8g2.sendBuffer();
}

// ============================================================
// NON-BLOCKING WEATHER / AQI FETCH
// ============================================================

void requestFetch() {
  lastUpdate = millis();
  fetchRequested = true;
}

// Runs on its own FreeRTOS task: HTTP waits never stall LEDs or the web server.
void fetchTask(void* param) {
  for (;;) {
    if (fetchRequested) {
      fetchRequested = false;
      LampMode m = currentMode;
      if (WiFi.status() == WL_CONNECTED && (m == MODE_WEATHER || m == MODE_AQI)) {
        doFetch(m);
      }
    }
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

void doFetch(LampMode mode) {
  FetchResult r;
  r.mode = mode;
  r.title = (mode == MODE_WEATHER) ? "WEATHER" : "AQI";

  WiFiClientSecure secureClient;
  if (USE_INSECURE_TLS) secureClient.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);

  String base = (mode == MODE_WEATHER)
    ? "https://api.openweathermap.org/data/2.5/weather"
    : "https://api.openweathermap.org/data/2.5/air_pollution";
  String url = base + "?lat=" + LATITUDE + "&lon=" + LONGITUDE + "&appid=" + API_KEY;
  if (mode == MODE_WEATHER) url += "&units=metric";

  bool ok = false;
  if (http.begin(secureClient, url)) {
    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
      String response = http.getString();
      DynamicJsonDocument doc(4096);
      if (!deserializeJson(doc, response)) {
        ok = true;

        if (mode == MODE_WEATHER) {
          int weatherId = doc["weather"][0]["id"] | 0;
          float temperature = doc["main"]["temp"] | 0.0;

          if      (weatherId >= 200 && weatherId < 300) { r.status = "Thunder"; r.color = CRGB::Purple; }
          else if (weatherId >= 300 && weatherId < 600) { r.status = "Rain";    r.color = CRGB::Blue; }
          else if (weatherId >= 600 && weatherId < 700) { r.status = "Snow";    r.color = CRGB::White; }
          else if (weatherId == 800)                    { r.status = "Sunny";   r.color = CRGB::Gold; }
          else if (weatherId > 800 && weatherId < 900)  { r.status = "Cloudy";  r.color = CRGB::SkyBlue; }
          else                                          { r.status = "Foggy";   r.color = CRGB::SlateGray; }

          r.metric = String(temperature, 1) + " \u00B0C";
        } else {
          int aqi = doc["list"][0]["main"]["aqi"] | 0;
          r.status = "Air Quality:";
          switch (aqi) {
            case 1: r.color = CRGB::Green;       r.metric = "1 - GOOD";      break;
            case 2: r.color = CRGB::YellowGreen; r.metric = "2 - FAIR";      break;
            case 3: r.color = CRGB::Yellow;      r.metric = "3 - MODERATE";  break;
            case 4: r.color = CRGB::OrangeRed;   r.metric = "4 - POOR";      break;
            case 5: r.color = CRGB::DarkRed;     r.metric = "5 - VERY POOR"; break;
            default: r.color = CRGB::Gray;       r.metric = "N/A";           break;
          }
        }
      }
    } else {
      Serial.printf("HTTP error: %d\n", httpCode);
    }
    http.end();
  }

  r.ok = ok;

  xSemaphoreTake(resultMutex, portMAX_DELAY);
  pendingResult = r;
  resultReady = true;
  xSemaphoreGive(resultMutex);
}

// Called from loop(): applies a finished fetch on the main task
// (the OLED and LED state are only ever touched here).
void applyFetchResult() {
  if (!resultReady) return;

  FetchResult r;
  xSemaphoreTake(resultMutex, portMAX_DELAY);
  r = pendingResult;
  resultReady = false;
  xSemaphoreGive(resultMutex);

  if (r.mode != currentMode) return;   // mode changed while fetching: discard

  if (!r.ok) {
    refreshOLED(r.title, "Fetch failed", "Will retry");
    return;
  }

  targetColor = r.color;
  refreshOLED(r.title, r.status, r.metric);
}

// ============================================================
// WEB ADMIN PANEL
// ============================================================

void handleAdminPanel() {
  String modeName;
  switch (currentMode) {
    case MODE_WEATHER: modeName = "Weather Tracking"; break;
    case MODE_AQI:     modeName = "Air Quality Tracking"; break;
    case MODE_RAINBOW: modeName = "Rainbow Ambient"; break;
    case MODE_CUSTOM:  modeName = "Custom Color"; break;
    case MODE_OFF:     modeName = "Lamp Off"; break;
    default:           modeName = "Unknown"; break;
  }

  String animName = (currentAnim == ANIM_BREATHE) ? "Animation: BREATHE" : "Animation: STATIC";

  char hex[8];
  snprintf(hex, sizeof(hex), "#%02x%02x%02x", customColor.r, customColor.g, customColor.b);

  String html = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Smart Lamp Dashboard</title>
<style>
body { font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif; background: #121212; color: #fff; margin: 0; padding: 15px; display: flex; justify-content: center; }
.dashboard { width: 100%; max-width: 360px; background: #1e1e1e; border-radius: 16px; padding: 20px; box-shadow: 0 8px 24px rgba(0,0,0,0.4); box-sizing: border-box; }
h1 { font-size: 20px; color: #4fc3f7; margin-top: 0; text-align: center; margin-bottom: 15px; }
.section { background: #262626; border-radius: 10px; padding: 12px; margin-bottom: 12px; }
.section-title { font-size: 11px; text-transform: uppercase; color: #888; margin-bottom: 8px; font-weight: bold; letter-spacing: 0.5px; text-align: left; }
.status-text { font-size: 15px; font-weight: bold; color: #4fc3f7; margin: 0; text-align: left; }
.mode-grid { display: grid; grid-template-columns: 1fr 1fr; gap: 8px; }
.btn { padding: 10px; font-size: 13px; color: white; border: none; border-radius: 6px; text-decoration: none; cursor: pointer; font-weight: bold; text-align: center; display: flex; align-items: center; justify-content: center; }
.btn-full { grid-column: span 2; }
.weather { background: #0288d1; }
.aqi { background: #388e3c; }
.rainbow { background: #b8860b; }
.custom { background: #7b1fa2; }
.off { background: #d32f2f; }
.anim-btn { background: #00838f; margin-top: 8px; font-size: 12px; }
.reset { background: #444; font-size: 12px; padding: 8px; width: 100%; }
.control-row { display: flex; align-items: center; justify-content: space-between; gap: 10px; }
input[type="color"] { border: none; width: 45px; height: 35px; border-radius: 6px; cursor: pointer; background: none; padding: 0; }
input[type="range"] { flex-grow: 1; cursor: pointer; accent-color: #4fc3f7; }
.sub-btn { background: #4fc3f7; color: #121212; border: none; padding: 8px 12px; border-radius: 6px; font-weight: bold; cursor: pointer; font-size: 13px; }
</style>
</head>
<body>
<div class="dashboard">
  <h1>Smart Lamp</h1>

  <div class="section">
    <div class="section-title">Status</div>
    <div class="status-text">MODE_NAME</div>
    <a class="btn anim-btn btn-full" href="/setanim">ANIM_LABEL</a>
  </div>

  <div class="section">
    <div class="section-title">Modes</div>
    <div class="mode-grid">
      <a class="btn weather" href="/setmode?m=0">Weather</a>
      <a class="btn aqi" href="/setmode?m=1">Air Quality</a>
      <a class="btn rainbow" href="/setmode?m=2">Rainbow</a>
      <a class="btn custom" href="/setmode?m=3">Custom</a>
      <a class="btn off btn-full" href="/setmode?m=4">Turn Lamp Off</a>
    </div>
  </div>

  <div class="section">
    <div class="section-title">Brightness</div>
    <form class="control-row" action="/setbrightness" method="GET">
      <input type="range" name="val" min="BRIGHT_MIN" max="BRIGHT_MAX" value="BRIGHT_VAL" oninput="this.nextElementSibling.value = this.value">
      <output style="color:#4fc3f7; font-weight:bold; min-width:30px; text-align:right;">BRIGHT_VAL</output>
      <button class="sub-btn" type="submit">Set</button>
    </form>
  </div>

  <div class="section">
    <div class="section-title">Custom Color</div>
    <form class="control-row" action="/setcolor" method="GET">
      <input type="color" name="hex" value="CUSTOM_HEX">
      <span style="font-size:12px; color:#aaa; flex-grow:1; text-align:left; padding-left:5px;">Pick &amp; Apply</span>
      <button class="sub-btn" type="submit">Apply</button>
    </form>
  </div>

  <form action="/resetwifi" method="POST" onsubmit="return confirm('Clear saved Wi-Fi and restart the lamp?');" style="margin-top:5px;">
    <button class="btn reset" type="submit">Reset Wi-Fi Settings</button>
  </form>
</div>
</body>
</html>
)rawliteral";

  html.replace("MODE_NAME", modeName);
  html.replace("ANIM_LABEL", animName);
  html.replace("BRIGHT_MIN", String(BRIGHTNESS_MIN));
  html.replace("BRIGHT_MAX", String(BRIGHTNESS_MAX));
  html.replace("BRIGHT_VAL", String(currentBrightness));
  html.replace("CUSTOM_HEX", String(hex));
  server.send(200, "text/html", html);
}

// ============================================================
// MODE & SETTINGS HANDLERS
// ============================================================

CRGB hexToCRGB(String hex) {
  if (hex.startsWith("#")) hex = hex.substring(1);
  long number = strtol(hex.c_str(), NULL, 16);
  return CRGB((number >> 16) & 0xFF, (number >> 8) & 0xFF, number & 0xFF);
}

void applyMode(LampMode mode, bool persist) {
  currentMode = mode;
  if (persist) saveSettings();

  switch (currentMode) {
    case MODE_WEATHER:
      targetColor = CRGB::Blue;
      refreshOLED("WEATHER", "Fetching weather", "PLEASE WAIT");
      break;
    case MODE_AQI:
      targetColor = CRGB::Green;
      refreshOLED("AQI", "Fetching air data", "PLEASE WAIT");
      break;
    case MODE_RAINBOW:
      refreshOLED("RAINBOW", "Lighting effect", "ACTIVE");
      break;
    case MODE_CUSTOM:
      targetColor = customColor;
      refreshOLED("CUSTOM", "Solid Color", "ACTIVE");
      break;
    case MODE_OFF:
      targetColor = CRGB::Black;
      refreshOLED("LAMP", "System state", "OFF");
      break;
  }

  if ((currentMode == MODE_WEATHER || currentMode == MODE_AQI) && WiFi.status() == WL_CONNECTED) {
    requestFetch();
  }
}

void handleSetMode() {
  if (server.hasArg("m")) {
    int mode = server.arg("m").toInt();
    if (mode >= MODE_WEATHER && mode <= MODE_OFF) {
      applyMode(static_cast<LampMode>(mode));
    }
  }
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "Mode updated");
}

void handleSetColor() {
  if (server.hasArg("hex")) {
    customColor = hexToCRGB(server.arg("hex"));
    saveSettings();
    if (currentMode == MODE_CUSTOM) {
      targetColor = customColor;
    }
  }
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "Color updated");
}

void handleSetAnim() {
  currentAnim = (currentAnim == ANIM_STATIC) ? ANIM_BREATHE : ANIM_STATIC;
  saveSettings();
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "Animation toggled");
}

void handleSetBrightness() {
  if (server.hasArg("val")) {
    int b = server.arg("val").toInt();
    if (b >= BRIGHTNESS_MIN && b <= BRIGHTNESS_MAX) {
      currentBrightness = static_cast<uint8_t>(b);
      FastLED.setBrightness(currentBrightness);
      FastLED.show();
      saveSettings();
    }
  }
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "Brightness updated");
}

void handleResetWiFi() {
  server.send(200, "text/html",
    "<html><body style='background:#121212;color:white;text-align:center;padding:50px;'>"
    "<h2>Wi-Fi settings cleared.</h2><p>Restarting Smart Lamp...</p></body></html>");
  delay(500);
  WiFiManager wm;
  wm.resetSettings();
  ESP.restart();
}

// ============================================================
// PHYSICAL BUTTONS
// ============================================================

// Mode touch switch (TTP223): debounced, one mode change per touch.
void handleButtonPress() {
  static unsigned long lastChange = 0;
  static bool lastTouched = false;
  static bool buttonActive = false;

  bool touched = (digitalRead(BUTTON_PIN) == TOUCH_PRESSED_LEVEL);

  if (touched != lastTouched) {
    lastChange = millis();
    lastTouched = touched;
  }

  if ((millis() - lastChange) > DEBOUNCE_DELAY) {
    if (touched && !buttonActive) {
      buttonActive = true;
      int nextMode = (static_cast<int>(currentMode) + 1) % 5;
      applyMode(static_cast<LampMode>(nextMode));
    } else if (!touched) {
      buttonActive = false;
    }
  }
}

// Wi-Fi reset button: must be HELD for 3 s (non-blocking, no accidental resets).
void handleWiFiResetButton() {
  static unsigned long pressStart = 0;

  if (digitalRead(WIFI_RESET_PIN) == LOW) {
    if (pressStart == 0) {
      pressStart = millis();
    } else if (millis() - pressStart >= WIFI_RESET_HOLD_MS) {
      refreshOLED("WIFI RESET", "Clearing config", "PLEASE WAIT");
      fill_solid(leds, NUM_LEDS, CRGB::Red);
      FastLED.show();
      delay(1000);

      WiFiManager wm;
      wm.resetSettings();
      ESP.restart();
    }
  } else {
    pressStart = 0;
  }
}

// ============================================================
// LED LIGHTING ENGINE
// ============================================================

void runLightingEngine() {
  unsigned long now = millis();

  if (currentMode == MODE_OFF) {
    if (now - lastFadeUpdate >= 20) {
      lastFadeUpdate = now;
      fadeToBlackBy(leds, NUM_LEDS, 40);
      FastLED.show();
    }
    return;
  }

  if (currentMode == MODE_RAINBOW) {
    if (now - lastRainbowUpdate >= 20) {
      lastRainbowUpdate = now;
      static uint8_t hue = 0;
      fill_rainbow(leds, NUM_LEDS, hue, 7);
      hue++;
      FastLED.show();
    }
    return;
  }

  // Weather / AQI / Custom
  EVERY_N_MILLISECONDS(20) {
    CRGB activeColor = targetColor;

    if (currentAnim == ANIM_BREATHE) {
      uint8_t wave = beatsin8(15, 40, 255);
      activeColor.nscale8_video(wave);
    }

    for (int i = 0; i < NUM_LEDS; i++) {
      leds[i] = blend(leds[i], activeColor, 32);
    }

    FastLED.show();
  }
}
