#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <math.h>
#include "wifi_credentials.h"

// --- XPT2046 Touch Pins (from board manual) ---
#define TOUCH_CLK 25
#define TOUCH_CS  33
#define TOUCH_DIN 32
#define TOUCH_OUT 39
#define TOUCH_IRQ 36

// --- Onboard RGB LED Pins (active LOW) ---
#define LED_R 4
#define LED_G 16
#define LED_B 17

TFT_eSPI tft = TFT_eSPI();
TFT_eSprite canvas = TFT_eSprite(&tft);

// Dedicated SPI bus for XPT2046 touch controller
SPIClass touchSPI = SPIClass(VSPI);
XPT2046_Touchscreen ts(TOUCH_CS, TOUCH_IRQ);

// 3D Cube geometry
float cube[8][3] = {
  {-1, -1, -1}, { 1, -1, -1}, { 1,  1, -1}, {-1,  1, -1},
  {-1, -1,  1}, { 1, -1,  1}, { 1,  1,  1}, {-1,  1,  1}
};
int edges[12][2] = {
  {0,1}, {1,2}, {2,3}, {3,0},
  {4,5}, {5,6}, {6,7}, {7,4},
  {0,4}, {1,5}, {2,6}, {3,7}
};

// Cube & Touch state
float angleX = 0.4, angleY = 0.6, angleZ = 0.0;
float velX = 0.03, velY = 0.02;
bool autoSpin = true;
bool wasTouching = false;
int lastTouchX = 0, lastTouchY = 0;
unsigned long lastTapTime = 0;

// Telemetry & Stock state
uint16_t hue = 0;
unsigned long lastUiTime = 0;
int frameCount = 0;
float currentFps = 0;

// --- Shared stock state ---
// Written by the stock task, read by drawRightPanel(). Guarded by a mutex
// because floats/char buffers written from another core are not safe to share
// through plain globals.
struct StockState {
  float price;
  float changePct;
  bool hasData;
  char status[24];
};

SemaphoreHandle_t stockMutex = nullptr;
StockState stockState = { 0.0f, 0.0f, false, "Connecting..." };

TaskHandle_t stockTaskHandle = nullptr;
volatile int stockFailCount = 0;            // written only by the stock task
volatile unsigned long lastFetchAttempt = 0; // written only by loop() / touch handler

uint16_t hsvToRgb565(uint16_t h, uint8_t s, uint8_t v) {
  uint8_t region = h / 60;
  uint8_t remainder = (h - (region * 60)) * 255 / 60;
  uint8_t p = (v * (255 - s)) >> 8;
  uint8_t q = (v * (255 - ((s * remainder) >> 8))) >> 8;
  uint8_t t = (v * (255 - ((s * (255 - remainder)) >> 8))) >> 8;
  uint8_t r, g, b;
  switch (region) {
    case 0: r = v; g = t; b = p; break;
    case 1: r = q; g = v; b = p; break;
    case 2: r = p; g = v; b = t; break;
    case 3: r = p; g = q; b = v; break;
    case 4: r = t; g = p; b = v; break;
    default: r = v; g = p; b = q; break;
  }
  return tft.color565(r, g, b);
}

// Mutex-guarded writer for the status text (used by both the stock task
// and the touch handler).
void setStockStatus(const char* msg) {
  if (stockMutex && xSemaphoreTake(stockMutex, portMAX_DELAY) == pdTRUE) {
    strncpy(stockState.status, msg, sizeof(stockState.status) - 1);
    stockState.status[sizeof(stockState.status) - 1] = 0;
    xSemaphoreGive(stockMutex);
  }
}

// Blocks until the stock task acknowledges the request. Never called from the
// stock task itself; only from loop()/handleTouch().
void requestStockFetch() {
  lastFetchAttempt = millis();
  if (stockTaskHandle) {
    xTaskNotifyGive(stockTaskHandle);
  }
}

// Failure backoff: 5s, 10s, 20s, 40s, then a 60s cap. Resets to 5s on success.
unsigned long stockRetryInterval() {
  static const unsigned long steps[] = { 5000UL, 10000UL, 20000UL, 40000UL, 60000UL };
  int idx = (stockFailCount < 0) ? 0 : (stockFailCount > 4 ? 4 : stockFailCount);
  return steps[idx];
}

// The blocking network work. Runs on the stock task so loop() never stalls.
void fetchVisaStockBlocking() {
  if (WiFi.status() != WL_CONNECTED) {
    setStockStatus("No Wi-Fi");
    return;
  }

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setUserAgent("Mozilla/5.0 (Windows NT 10.0; Win64; x64)");
  http.setTimeout(8000);

  // Yahoo Finance chart API (v8). Returns {"chart":{"result":[{...meta...}]}},
  // which matches the parsing below — unlike https://yahoo.com, which returns
  // the newsletter HTML and always failed to parse.
  const char* hosts[] = {
    "https://query1.finance.yahoo.com/v8/finance/chart/V?range=1d&interval=1m",
    "https://query2.finance.yahoo.com/v8/finance/chart/V?range=1d&interval=1m"
  };

  int code = -1;
  String payload;
  for (size_t i = 0; i < sizeof(hosts) / sizeof(hosts[0]); i++) {
    if (http.begin(client, hosts[i])) {
      code = http.GET();
      if (code == HTTP_CODE_OK) {
        payload = http.getString();
        http.end();
        break;
      }
      http.end();
    }
  }

  if (code != HTTP_CODE_OK) {
    char buf[24];
    snprintf(buf, sizeof(buf), "HTTP %d", code);
    setStockStatus(buf);
    stockFailCount += 1;
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, payload)) {
    setStockStatus("Parse Err");
    stockFailCount += 1;
    return;
  }

  JsonObject meta = doc["chart"]["result"][0]["meta"];
  if (meta.isNull()) {
    setStockStatus("No Data");
    stockFailCount += 1;
    return;
  }

  float price = meta["regularMarketPrice"] | 0.0f;
  float prevClose = meta["chartPreviousClose"] | price;
  if (prevClose <= 0.0f) prevClose = meta["previousClose"] | price;
  if (price <= 0.0f) {
    setStockStatus("No Price");
    stockFailCount += 1;
    return;
  }

  if (stockMutex && xSemaphoreTake(stockMutex, portMAX_DELAY) == pdTRUE) {
    stockState.price = price;
    stockState.changePct = (prevClose > 0.0f) ? ((price - prevClose) / prevClose) * 100.0f : 0.0f;
    stockState.hasData = true;
    strncpy(stockState.status, "LIVE", sizeof(stockState.status) - 1);
    stockState.status[sizeof(stockState.status) - 1] = 0;
    xSemaphoreGive(stockMutex);
  }

  stockFailCount = 0; // success resets the backoff
}

// FreeRTOS task that performs one blocking fetch per notification and then
// goes back to sleep, keeping the render loop responsive.
void stockTask(void* param) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    fetchVisaStockBlocking();
  }
}

void drawHeader() {
  tft.fillRect(0, 0, 320, 36, tft.color565(18, 22, 34));
  tft.drawFastHLine(0, 36, 320, tft.color565(0, 220, 255));
  tft.setTextColor(TFT_WHITE, tft.color565(18, 22, 34));
  tft.drawString("ESP32 TOUCH + VISA (V)", 10, 10, 2);

  for (int i = 0; i < 80; i++) {
    tft.drawFastVLine(230 + i, 11, 14, hsvToRgb565(i * 4, 255, 255));
  }
}

void drawRightPanel() {
  // Snapshot shared stock state once so the whole panel draws consistently.
  StockState s = {};
  if (stockMutex && xSemaphoreTake(stockMutex, portMAX_DELAY) == pdTRUE) {
    s = stockState;
    xSemaphoreGive(stockMutex);
  }

  int px = 212;
  uint16_t cardBg = tft.color565(18, 22, 34);
  uint16_t border = tft.color565(45, 55, 80);

  // Top Card: Visa Stock Price
  tft.fillRoundRect(px, 42, 102, 106, 6, cardBg);
  tft.drawRoundRect(px, 42, 102, 106, 6, border);

  tft.setTextColor(TFT_CYAN, cardBg);
  tft.drawString("VISA (NYSE:V)", px + 8, 50, 1);

  if (s.hasData) {
    tft.setTextColor(TFT_WHITE, cardBg);
    tft.drawString("$" + String(s.price, 2), px + 8, 66, 4);

    uint16_t chgColor = (s.changePct >= 0) ? TFT_GREEN : TFT_RED;
    String sign = (s.changePct >= 0) ? "+" : "";
    tft.setTextColor(chgColor, cardBg);
    tft.drawString(sign + String(s.changePct, 2) + "%", px + 8, 98, 2);

    tft.setTextColor(TFT_SILVER, cardBg);
    tft.drawString("Tap: Refresh", px + 8, 128, 1);
  } else {
    tft.setTextColor(TFT_YELLOW, cardBg);
    tft.drawString(s.status, px + 8, 76, 2);
    tft.setTextColor(TFT_SILVER, cardBg);
    tft.drawString(WiFi.status() == WL_CONNECTED ? "Wi-Fi OK" : "Offline", px + 8, 104, 1);
  }

  // Bottom Card: FPS & Spin Mode
  tft.fillRoundRect(px, 154, 102, 82, 6, cardBg);
  tft.drawRoundRect(px, 154, 102, 82, 6, border);

  tft.setTextColor(TFT_CYAN, cardBg);
  tft.drawString("RENDER SPEED", px + 8, 162, 1);
  tft.setTextColor(TFT_GREEN, cardBg);
  tft.drawString(String(currentFps, 1) + " FPS", px + 8, 176, 2);

  tft.setTextColor(autoSpin ? TFT_MAGENTA : TFT_ORANGE, cardBg);
  tft.drawString(autoSpin ? "MODE: AUTO" : "MODE: DRAG", px + 8, 200, 1);
  tft.setTextColor(TFT_SILVER, cardBg);
  tft.drawString("Tap to toggle", px + 8, 216, 1);
}

void setup() {
  Serial.begin(115200);

  // Shared-state mutex + background stock task (must exist before any
  // drawRightPanel() call reads the snapshot).
  stockMutex = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(
      stockTask,        // function
      "stockFetch",     // name
      16384,            // stack (TLS handshake needs headroom)
      nullptr,          // arg
      1,                // priority
      &stockTaskHandle, // handle
      tskNO_AFFINITY);  // any core

  pinMode(LED_R, OUTPUT); digitalWrite(LED_R, HIGH);
  pinMode(LED_G, OUTPUT); digitalWrite(LED_G, HIGH);
  pinMode(LED_B, OUTPUT); digitalWrite(LED_B, HIGH);

  // Initialize TFT
  tft.init();
  tft.setRotation(1); // Landscape 320x240
  tft.fillScreen(TFT_BLACK);
  // tft.invertDisplay(true); // Uncomment if colors look inverted

  // Initialize XPT2046 Touch on dedicated SPI pins
  touchSPI.begin(TOUCH_CLK, TOUCH_OUT, TOUCH_DIN, TOUCH_CS);
  ts.begin(touchSPI);
  ts.setRotation(1);

  drawHeader();
  drawRightPanel();

  canvas.setColorDepth(16);
  canvas.createSprite(200, 195);

  // Start non-blocking Wi-Fi connection
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(WIFI_HOSTNAME);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  Serial.print("Init is done\n");
}

void handleTouch() {
  if (ts.tirqTouched() && ts.touched()) {
    TS_Point p = ts.getPoint();

    // Map raw XPT2046 coordinates (approx 250..3800) to 320x240 screen
    int tx = map(p.x, 250, 3800, 0, 320);
    int ty = map(p.y, 250, 3800, 0, 240);
    tx = constrain(tx, 0, 319);
    ty = constrain(ty, 0, 239);

    if (!wasTouching) {
      wasTouching = true;
      lastTouchX = tx;
      lastTouchY = ty;

      // Handle taps on right-hand cards (debounced)
      if (tx >= 212 && millis() - lastTapTime > 350) {
        lastTapTime = millis();
        if (ty >= 42 && ty <= 148) {
          // Clear data so the panel shows "Updating..." until the task
          // posts a fresh result, then trigger a non-blocking refresh.
          if (stockMutex && xSemaphoreTake(stockMutex, portMAX_DELAY) == pdTRUE) {
            stockState.hasData = false;
            strncpy(stockState.status, "Updating...", sizeof(stockState.status) - 1);
            stockState.status[sizeof(stockState.status) - 1] = 0;
            xSemaphoreGive(stockMutex);
          }
          drawRightPanel();
          requestStockFetch();
        } else if (ty >= 154) {
          autoSpin = !autoSpin;
          if (autoSpin) { velX = 0.03; velY = 0.02; }
          drawRightPanel();
        }
      }
    } else if (tx < 210) {
      // Dragging on the 3D viewport spins the cube with momentum
      int dx = tx - lastTouchX;
      int dy = ty - lastTouchY;
      velY = dx * 0.015;
      velX = -dy * 0.015;
      angleY += velY;
      angleX += velX;
      lastTouchX = tx;
      lastTouchY = ty;
    }
  } else {
    wasTouching = false;
  }
}

void loop() {
  handleTouch();

  // Clear sprite & draw grid
  canvas.fillSprite(TFT_BLACK);
  uint16_t gridColor = tft.color565(15, 28, 40);
  for (int x = 0; x < 200; x += 20) canvas.drawFastVLine(x, 0, 195, gridColor);
  for (int y = 0; y < 195; y += 20) canvas.drawFastHLine(0, y, 200, gridColor);

  // Project 3D cube vertices
  int projected[8][2];
  float scale = 58.0 + sin(angleX * 2.0) * 8.0;

  for (int i = 0; i < 8; i++) {
    float x = cube[i][0], y = cube[i][1], z = cube[i][2];
    float y1 = y * cos(angleX) - z * sin(angleX);
    float z1 = y * sin(angleX) + z * cos(angleX);
    float x2 = x * cos(angleY) + z1 * sin(angleY);
    float z2 = -x * sin(angleY) + z1 * cos(angleY);
    float x3 = x2 * cos(angleZ) - y1 * sin(angleZ);
    float y3 = x2 * sin(angleZ) + y1 * cos(angleZ);

    float fov = 3.2 / (3.2 + z2);
    projected[i][0] = 100 + (int)(x3 * scale * fov);
    projected[i][1] = 98 + (int)(y3 * scale * fov);
  }

  for (int i = 0; i < 12; i++) {
    uint16_t edgeColor = hsvToRgb565((hue + i * 25) % 360, 255, 255);
    canvas.drawLine(projected[edges[i][0]][0], projected[edges[i][0]][1],
                    projected[edges[i][1]][0], projected[edges[i][1]][1], edgeColor);
    canvas.drawLine(projected[edges[i][0]][0] + 1, projected[edges[i][0]][1],
                    projected[edges[i][1]][0] + 1, projected[edges[i][1]][1], edgeColor);
  }

  for (int i = 0; i < 8; i++) {
    canvas.fillCircle(projected[i][0], projected[i][1], 4, TFT_WHITE);
  }

  // Draw touch crosshair feedback inside viewport while dragging
  if (wasTouching && lastTouchX < 200) {
    canvas.drawCircle(lastTouchX - 6, lastTouchY - 42, 8, TFT_CYAN);
  }

  canvas.pushSprite(6, 42);

  // Apply rotation & inertia damping when not touching
  if (!wasTouching) {
    angleX += velX;
    angleY += velY;
    if (!autoSpin) {
      velX *= 0.94;
      velY *= 0.94;
    } else {
      angleZ += 0.01;
    }
  }
  hue = (hue + 3) % 360;

  // Fetch the stock price only (a) on boot and (b) on an explicit tap of the
  // stock panel (handled in handleTouch()). No periodic/minute-based refresh
  // and no market-hours gating. While no data is present (e.g. Wi-Fi still
  // connecting, or a failed boot fetch), retry on the backoff schedule until
  // the first successful fetch. The fetch runs on the stock task and never
  // blocks this loop.
  if (WiFi.status() == WL_CONNECTED) {
    unsigned long now = millis();

    bool hasData = false;
    if (stockMutex && xSemaphoreTake(stockMutex, portMAX_DELAY) == pdTRUE) {
      hasData = stockState.hasData;
      xSemaphoreGive(stockMutex);
    }

    if (!hasData) {
      bool bootFetchDue = (lastFetchAttempt == 0 || now - lastFetchAttempt >= stockRetryInterval());
      if (bootFetchDue) {
        setStockStatus("Updating...");
        requestStockFetch();
      }
    }
  }

  // Update FPS & RGB LED every 300ms
  frameCount++;
  unsigned long now = millis();
  if (now - lastUiTime >= 300) {
    currentFps = frameCount * 1000.0 / (now - lastUiTime);
    frameCount = 0;
    lastUiTime = now;

    digitalWrite(LED_R, (hue < 120 || hue > 300) ? LOW : HIGH);
    digitalWrite(LED_G, (hue >= 60 && hue < 240) ? LOW : HIGH);
    digitalWrite(LED_B, (hue >= 180) ? LOW : HIGH);

    drawRightPanel();
  }
}
