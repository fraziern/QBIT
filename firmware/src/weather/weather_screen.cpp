// ==========================================================================
//  QBIT -- Weather screen implementation
//
//  Layout (128x64, U8G2 y = baseline):
//    y≈10     : Location title; ~3px gap below, then main content.
//    Left: 2x condition icon from y≈17; temperature baseline ~62 (fits 64 rows).
//    Right: small icons ~x=58, text from x=75 (gap after icons; strings fit <128).
//
//  APIs used (plain HTTP, no HTTPS — avoids cert overhead on ESP32-C3):
//    Weather: http://api.open-meteo.com  (redirects to HTTPS internally)
//
//  NOTE: We use plain http:// so WiFiClient (not WiFiClientSecure) is
//  sufficient, keeping RAM usage low.  HTTPClient follows redirects like the
//  geocoding handler in web_dashboard.cpp.
// ==========================================================================
#include "weather_screen.h"
#include "weather_icons.h"
#include "../settings.h"
#include "../display_helpers.h"
#include "../app_state.h"

#include <U8g2lib.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <math.h>
#include <time.h>

// ==========================================================================
//  External display object (created in main.cpp, used by display_task.cpp)
// ==========================================================================
extern U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2;
extern void rotateBuffer180();

// ==========================================================================
//  Cache configuration
// ==========================================================================
// Open-Meteo refetch interval (enter screen, background tick while staying on it).
#define WEATHER_CACHE_MS           (60UL * 60UL * 1000UL) // 1 hour
// After a stale fetch fails, wait before retrying (avoids hammering APIs / Wi-Fi).
#define WEATHER_RETRY_INTERVAL_MS  (60UL * 1000UL)        // 1 minute
#define WEATHER_HTTP_TIMEOUT       8000                   // 8 s per request

// ==========================================================================
//  Cached weather data
// ==========================================================================
static unsigned long _lastFetchMs     = 0;
static bool          _hasData         = false;

static float    _temperature          = 0.0f;
static float    _tempHigh             = 0.0f;  // today, Celsius
static float    _tempLow              = 0.0f;
static int16_t  _precipMax            = -1;    // today max precip probability %, -1 = unavailable
static uint8_t  _wmoCode              = 0;

// --------------------------------------------------------------------------
//  Moon phase (computed locally from system time; no API needed)
//  Returns 0..1: 0 = new, 0.25 = first quarter, 0.5 = full, 0.75 = last quarter
// --------------------------------------------------------------------------
static bool moonPhaseAvailable() { return time(nullptr) > 24 * 3600; }

static float moonPhase() {
    const double kSynodic = 29.530588853;
    const double kRefNewMoon = 947182440.0;  // 2000-01-06 18:14 UTC
    double days = ((double)time(nullptr) - kRefNewMoon) / 86400.0;
    double p = fmod(days / kSynodic, 1.0);
    if (p < 0) p += 1.0;
    return (float)p;
}

// Outline circle with the lit portion filled (northern-hemisphere orientation).
static void drawMoon(int cx, int cy, int r, float phase) {
    u8g2.drawCircle(cx, cy, r, U8G2_DRAW_ALL);
    float c = cosf(phase * 2.0f * (float)M_PI);
    bool waxing = phase < 0.5f;
    for (int dy = -r; dy <= r; dy++) {
        int w = (int)(sqrtf((float)(r * r - dy * dy)) + 0.5f);
        int t = (int)(w * c + (c >= 0 ? 0.5f : -0.5f));
        int x0, x1;
        if (waxing) { x0 = t;  x1 = w; }    // lit on the right
        else        { x0 = -w; x1 = -t; }   // lit on the left
        if (x1 >= x0) u8g2.drawHLine(cx + x0, cy + dy, x1 - x0 + 1);
    }
}

// ==========================================================================
//  HTTP GET helper (returns body string or empty on error)
// ==========================================================================
static String httpGet(const char *url) {
    HTTPClient http;
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    http.setTimeout(WEATHER_HTTP_TIMEOUT);
    http.begin(url);
    int code = http.GET();
    String body;
    if (code >= 200 && code < 300) {
        body = http.getString();
    }
    http.end();
    return body;
}

// ==========================================================================
//  Fetch fresh weather from Open-Meteo
// ==========================================================================
static bool fetchWeatherData() {
    float lat = getWeatherLat();
    float lon = getWeatherLon();

    // --- Weather API ---
    char weatherUrl[256];
    snprintf(weatherUrl, sizeof(weatherUrl),
        "http://api.open-meteo.com/v1/forecast"
        "?latitude=%.4f&longitude=%.4f"
        "&current=temperature_2m,weather_code"
        "&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max"
        "&timezone=auto&forecast_days=1",
        lat, lon);

    String weatherBody = httpGet(weatherUrl);
    if (weatherBody.length() == 0) return false;

    {
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, weatherBody);
        if (err) return false;
        JsonObject cur = doc["current"];
        if (cur.isNull()) return false;
        _temperature = cur["temperature_2m"].as<float>();
        _wmoCode     = (uint8_t)cur["weather_code"].as<int>();
        JsonObject day = doc["daily"];
        _tempHigh  = day["temperature_2m_max"][0] | _temperature;
        _tempLow   = day["temperature_2m_min"][0] | _temperature;
        _precipMax = day["precipitation_probability_max"][0] | -1;
    }

    return true;
}

// ==========================================================================
//  Render weather screen from cache
//
//  Current visual style is intentionally "info-only" (no frame or dividers).
//  Content is arranged in two logical columns using `dividerX`:
//    - Left side: condition icon, moon phase and large temperature
//    - Right side: today's high / low and max precipitation chance
// ==========================================================================
void weatherScreenDraw() {
    if (!_hasData) {
        showText("[ Weather ]", "", "No data.", "Re-enter to refresh  2x = menu");
        return;
    }

    u8g2.clearBuffer();
    u8g2.setFontMode(1);   // transparent — text doesn't black out background
    u8g2.setBitmapMode(1); // transparent — XBM doesn't black out background

    const uint8_t dividerX = 62;        // logical split; no divider line is drawn
    const uint8_t leftW = dividerX;
    const uint8_t rightX = dividerX + 1;

    // Right column: three label/value rows; labels left, values right-aligned.
    const uint8_t rightLabelX = rightX + 4;
    const uint8_t rightValueEnd = 124;
    const uint8_t yRow1 = 28, yRow2 = 42, yRow3 = 56;

    // --- Top bar: location name ---
    u8g2.setFont(u8g2_font_6x10_tr);
    String locName = getWeatherDisplayName();
    String title = "[ " + locName + " ]";
    while (title.length() > 0 && u8g2.getStrWidth(title.c_str()) > 126) {
        if (locName.length() > 3) {
            locName = locName.substring(0, locName.length() - 1);
            title = "[ " + locName + "... ]";
        } else {
            break;
        }
    }
    uint8_t locW = u8g2.getStrWidth(title.c_str());
    u8g2.drawStr((128 - locW) / 2, 10, title.c_str());

    // --- Condition icon (1x) + moon phase, top of left column ---
    WeatherIconInfo ico = getWeatherIcon(_wmoCode);
    const uint8_t yTopRow = 15;
    const uint8_t moonR = 7;
    const uint8_t gapTop = 8;
    uint8_t topW = ico.width + gapTop + moonR * 2 + 1;
    uint8_t topX = (leftW - topW) / 2;
    u8g2.drawXBM(topX, yTopRow, ico.width, 16, ico.bits);
    if (moonPhaseAvailable()) {
        drawMoon(topX + ico.width + gapTop + moonR, yTopRow + 8, moonR, moonPhase());
    }

    // --- Right column: high / low / precipitation chance ---
    const bool useF = getWeatherFahrenheit();
    auto toShown = [useF](float c) {
        float v = useF ? (c * 9.0f / 5.0f + 32.0f) : c;  // cache is always Celsius
        return (int)(v + (v >= 0 ? 0.5f : -0.5f));
    };
    auto drawRow = [&](uint8_t y, const char *label, const char *val) {
        u8g2.setFont(u8g2_font_6x10_tr);
        u8g2.drawStr(rightLabelX, y, label);
        u8g2.drawStr(rightValueEnd - u8g2.getStrWidth(val), y, val);
    };
    char buf[12];
    snprintf(buf, sizeof(buf), "%d", toShown(_tempHigh));
    drawRow(yRow1, "High", buf);
    snprintf(buf, sizeof(buf), "%d", toShown(_tempLow));
    drawRow(yRow2, "Low", buf);
    if (_precipMax >= 0) snprintf(buf, sizeof(buf), "%d%%", (int)_precipMax);
    else strlcpy(buf, "--", sizeof(buf));
    drawRow(yRow3, "Rain", buf);

    const float tempShown = useF ? (_temperature * 9.0f / 5.0f + 32.0f) : _temperature;  // cache is always Celsius
    int tempInt = (int)(tempShown + (tempShown >= 0 ? 0.5f : -0.5f));
    char tempNumBuf[8];
    // Some u8g2 fonts don't include the degree glyph; draw it manually.
    snprintf(tempNumBuf, sizeof(tempNumBuf), "%d", tempInt);
    u8g2.setFont(u8g2_font_logisoso22_tn);   // large digits (22px tall)
    uint8_t numW = u8g2.getStrWidth(tempNumBuf);
    const char *unitStr = useF ? "F" : "C";
    u8g2.setFont(u8g2_font_7x14B_tr);
    uint8_t cW = u8g2.getStrWidth(unitStr);
    const uint8_t unitGap = 5; // room for the degree marker
    uint8_t tempValW = numW + unitGap + cW;
    int tempX = (leftW - tempValW) / 2;
    if (tempX < 0) tempX = 0;
    int tempY = 62;
    int cX = tempX + numW + unitGap;
    u8g2.setFont(u8g2_font_logisoso22_tn);
    u8g2.drawStr(tempX, tempY, tempNumBuf);
    u8g2.setFont(u8g2_font_7x14B_tr);
    u8g2.drawStr(cX, tempY - 8, unitStr);
    // Degree marker next to the unit, near the top of the digits.
    u8g2.drawCircle(cX - 2, tempY - 20, 1, U8G2_DRAW_ALL);

    u8g2.setFontMode(0);
    u8g2.setBitmapMode(0);

    rotateBuffer180();
    u8g2.sendBuffer();
}

bool weatherScreenHasData() { return _hasData; }

bool weatherScreenRefreshNow() {
    bool ok = fetchWeatherData();
    if (ok) {
        _hasData = true;
        _lastFetchMs = millis();
    }
    return ok;
}

// ==========================================================================
//  While on WEATHER_SCREEN: hourly background refresh (no full-screen "Loading")
// ==========================================================================
void weatherScreenIdleTick() {
    if (WiFi.status() != WL_CONNECTED)
        return;
    if (!_hasData)
        return;

    unsigned long now = millis();
    if ((unsigned long)(now - _lastFetchMs) < WEATHER_CACHE_MS)
        return;

    static unsigned long s_lastAttemptMs = 0;
    if (s_lastAttemptMs != 0 &&
        (unsigned long)(now - s_lastAttemptMs) < WEATHER_RETRY_INTERVAL_MS) {
        return;
    }
    s_lastAttemptMs = now;

    if (weatherScreenRefreshNow())
        weatherScreenDraw();
}

// ==========================================================================
//  Enter: cache check → optional fetch → draw
// ==========================================================================
void weatherScreenEnter() {
    unsigned long now = millis();
    bool stale = (!_hasData) || (now - _lastFetchMs >= WEATHER_CACHE_MS);

    if (!stale) {
        weatherScreenDraw();
        return;
    }

    // Show loading indicator while fetching
    showText("[ Weather ]", "", "Loading...", "");

    bool ok = weatherScreenRefreshNow();
    if (!ok) {
        // Keep stale data if we have it; otherwise show error
        if (!_hasData) {
            showText("[ Weather ]", "", "Fetch failed.", "Re-enter to retry");
            return;
        }
        // Draw with stale data
    }

    weatherScreenDraw();
}

// ==========================================================================
//  Invalidate cache (call after location change)
// ==========================================================================
void weatherScreenInvalidateCache() {
    _hasData    = false;
    _lastFetchMs = 0;
}
