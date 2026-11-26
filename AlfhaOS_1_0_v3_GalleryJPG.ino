#include <Arduino.h>
#include <SPI.h>
#include <SD_MMC.h>
#include <WiFi.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <TJpg_Decoder.h>
#include "esp_camera.h"

// ================= PIN CONFIG (VERIFY FOR YOUR WIRING) =================
#define PIN_FLASH_LED   4    // ESP32-CAM onboard LED (free in 1-bit SD mode)
#define PIN_LCD_CS      12   // Adjust free GPIOs for your ST7789 display
#define PIN_LCD_DC      13
#define PIN_LCD_RST     15   // Display RES (or -1 if tied to reset/VCC)
#define PIN_LCD_BLK     14   // Display BLK -> PWM (brightness & nightlight off)

// 5-key analog AD keyboard module (OUT -> ADC pin)
// Layout: UP, RIGHT, LEFT, DOWN, CLICK (select/press)
#define PIN_AD_KEY      33   // Recommended ADC1 pin (e.g. 33 / 32 / 34 / 35 / 36)

// AI-Thinker ESP32-CAM default camera pinout
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27

#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

// ================= ADC CALIBRATION (12-BIT: 0..4095) =================
#define ADC_NONE_MIN    3800
#define ADC_CLICK_MAX   300
#define ADC_UP_MIN      350
#define ADC_UP_MAX      950
#define ADC_RIGHT_MIN   1000
#define ADC_RIGHT_MAX   1750
#define ADC_LEFT_MIN    1800
#define ADC_LEFT_MAX    2550
#define ADC_DOWN_MIN    2600
#define ADC_DOWN_MAX    3450

// ================= PWM (LEDC) =================
#define PWM_FLASH_CH    0
#define PWM_BLK_CH      1
#define PWM_FREQ        5000
#define PWM_RES         8

// ================= ST7789 RESOLUTION (280x240 LANDSCAPE) =================
#define SCREEN_W        280
#define SCREEN_H        240

#define CLOSE_BTN_X     246
#define CLOSE_BTN_Y     4
#define CLOSE_BTN_W     28
#define CLOSE_BTN_H     20

#define CANVAS_W        168
#define CANVAS_H        148
#define CANVAS_X        10
#define CANVAS_Y        38
#define PALETTE_SIZE    8

// ================= RGB565 COLORS =================
#define COL_BLACK       ST77XX_BLACK
#define COL_WHITE       ST77XX_WHITE
#define COL_RED         ST77XX_RED
#define COL_ORANGE      ST77XX_ORANGE
#define COL_YELLOW      ST77XX_YELLOW
#define COL_GREEN       ST77XX_GREEN
#define COL_BLUE        ST77XX_BLUE
#define COL_CYAN        ST77XX_CYAN
#define COL_MAGENTA     ST77XX_MAGENTA
#define COL_PURPLE      0x781F
#define COL_DARKGREY    0x4208
#define COL_LIGHTGREY   0xC618
#define COL_DARKGREEN   0x0320
#define COL_NAVY        0x000F

#define COL_SKY_LIGHT   0x9E7F
#define COL_SKY_MID     0x4C5D
#define COL_BLUE_DEEP   0x1156
#define COL_CARD_BG     0x194B
#define COL_CARD_SEL    0x07FF
#define COL_CURSOR_FILL 0x0000
#define COL_CURSOR_EDGE 0xFFFF

enum KeyCode {
  KEY_NONE = 0,
  KEY_UP,
  KEY_DOWN,
  KEY_LEFT,
  KEY_RIGHT,
  KEY_CLICK
};

enum AppMode {
  MODE_MENU,
  MODE_SETTINGS,
  MODE_CAMERA,
  MODE_GALLERY,
  MODE_PAINT,
  MODE_PONG,
  MODE_SNAKE,
  MODE_NIGHTLIGHT,
  MODE_RYAN_POPUP
};

AppMode currentMode = MODE_MENU;
int menuIndex = 0;
int settingsIndex = 0;

bool sdReady = false;
bool cameraReady = false;
bool antiSleepPulse = true;
uint8_t lcdBrightness = 200;
uint8_t nightBrightness = 45;

// Black cursor state + dirty-rect tracking to avoid full-screen flicker
int cursorX = 52;
int cursorY = 58;
int drawnCursorX = -100;
int drawnCursorY = -100;
bool onCloseButton = false;

int photoCounter = 1;
int paintSaveCounter = 1;

// Paint RAM/PSRAM canvas buffer (stores palette index 0..7, 7 = WHITE)
uint8_t* paintBuffer = nullptr;

const char* menuItems[6] = {
  "SETTINGS",
  "CAMERA",
  "GALLERY",
  "PAINT",
  "PING PONG",
  "SNAKE"
};
const int MENU_COUNT = 6;

const uint16_t paintPalette[PALETTE_SIZE] = {
  COL_RED, COL_ORANGE, COL_YELLOW, COL_GREEN,
  COL_BLUE, COL_PURPLE, COL_BLACK, COL_WHITE
};
const char* colorNames[PALETTE_SIZE] = {
  "RED", "ORANGE", "YELLOW", "GREEN",
  "BLUE", "PURPLE", "BLACK", "WHITE"
};

int paintColorIdx = 0;

// Ping Pong state (280x240)
int paddleY = 95;
int prevPaddleY = 95;
int ballX = 140;
int ballY = 120;
int prevBallX = 140;
int prevBallY = 120;
int ballVX = 4;
int ballVY = 3;
int pongScore = 0;
unsigned long lastPongTick = 0;

// Snake state (280x240)
#define MAX_SNAKE_LEN 120
int snakeX[MAX_SNAKE_LEN];
int snakeY[MAX_SNAKE_LEN];
int snakeLen = 4;
int snakeDirX = 1;
int snakeDirY = 0;
int foodX = 140;
int foodY = 120;
int snakeScore = 0;
unsigned long lastSnakeTick = 0;

Adafruit_ST7789 tft(PIN_LCD_CS, PIN_LCD_DC, PIN_LCD_RST);

// Forward declarations
void drawMenu();
void drawMenuTile(int i);
void drawSettings();
void drawSettingsItem(int i);
void drawCameraScreen(const char* statusMsg, uint16_t statusColor);
void drawGalleryScreen();
void drawPaintCanvasRegion(int rx, int ry, int rw, int rh);

// ================= TJpg_Decoder CALLBACK & FILE READER =================
bool tjpgPushCallback(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* bitmap) {
  if (y >= SCREEN_H || x >= SCREEN_W) return false;
  if (x + w > SCREEN_W) w = SCREEN_W - x;
  if (y + h > SCREEN_H) h = SCREEN_H - y;
  if (w == 0 || h == 0) return false;
  tft.drawRGBBitmap(x, y, bitmap, w, h);
  return true;
}

uint32_t sdJpgReadCallback(uint32_t offset, uint8_t* buf, uint32_t len, void* userData) {
  File* f = reinterpret_cast<File*>(userData);
  if (!f || !(*f)) return 0;
  if (!f->seek(offset)) return 0;
  return f->read(buf, len);
}

// ================= CAMERA INIT =================
bool initCameraHardware() {
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_2;
  config.ledc_timer   = LEDC_TIMER_1;
  config.pin_d0       = Y2_GPIO_NUM;
  config.pin_d1       = Y3_GPIO_NUM;
  config.pin_d2       = Y4_GPIO_NUM;
  config.pin_d3       = Y5_GPIO_NUM;
  config.pin_d4       = Y6_GPIO_NUM;
  config.pin_d5       = Y7_GPIO_NUM;
  config.pin_d6       = Y8_GPIO_NUM;
  config.pin_d7       = Y9_GPIO_NUM;
  config.pin_xclk     = XCLK_GPIO_NUM;
  config.pin_pclk     = PCLK_GPIO_NUM;
  config.pin_vsync    = VSYNC_GPIO_NUM;
  config.pin_href     = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn     = PWDN_GPIO_NUM;
  config.pin_reset    = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;

  if (psramFound()) {
    config.frame_size   = FRAMESIZE_VGA;
    config.jpeg_quality = 12;
    config.fb_count     = 2;
  } else {
    config.frame_size   = FRAMESIZE_QVGA;
    config.jpeg_quality = 15;
    config.fb_count     = 1;
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x\n", err);
    return false;
  }

  sensor_t* s = esp_camera_sensor_get();
  if (s != nullptr) {
    s->set_brightness(s, 0);
    s->set_contrast(s, 0);
    s->set_saturation(s, 0);
  }
  return true;
}

// ================= SD AUTO-NUMBERING SCAN =================
void initSdCounters() {
  photoCounter = 1;
  paintSaveCounter = 1;
  if (!sdReady) return;

  File root = SD_MMC.open("/");
  if (!root) return;

  while (File entry = root.openNextFile()) {
    if (!entry.isDirectory()) {
      const char* rawName = entry.name();
      const char* base = strrchr(rawName, '/');
      base = base ? (base + 1) : rawName;

      int num = 0;
      if (sscanf(base, "PHOTO_%d.JPG", &num) == 1 || sscanf(base, "photo_%d.jpg", &num) == 1) {
        if (num >= photoCounter) photoCounter = num + 1;
      } else if (sscanf(base, "PAINT_%d.TXT", &num) == 1 || sscanf(base, "paint_%d.txt", &num) == 1) {
        if (num >= paintSaveCounter) paintSaveCounter = num + 1;
      }
    }
    entry.close();
  }
  root.close();
}

// ================= 5-KEY AD MODULE INPUT =================
int readAvgAdc() {
  long sum = 0;
  for (int i = 0; i < 4; i++) {
    sum += analogRead(PIN_AD_KEY);
  }
  return (int)(sum / 4);
}

KeyCode decodeAdc(int val) {
  if (val >= ADC_NONE_MIN) return KEY_NONE;
  if (val <= ADC_CLICK_MAX) return KEY_CLICK;
  if (val >= ADC_UP_MIN && val <= ADC_UP_MAX) return KEY_UP;
  if (val >= ADC_RIGHT_MIN && val <= ADC_RIGHT_MAX) return KEY_RIGHT;
  if (val >= ADC_LEFT_MIN && val <= ADC_LEFT_MAX) return KEY_LEFT;
  if (val >= ADC_DOWN_MIN && val <= ADC_DOWN_MAX) return KEY_DOWN;
  return KEY_NONE;
}

KeyCode pollKeyPressed() {
  static KeyCode lastStableKey = KEY_NONE;
  static unsigned long lastEventTime = 0;

  int raw = readAvgAdc();
  KeyCode k = decodeAdc(raw);

  if (k == KEY_NONE) {
    lastStableKey = KEY_NONE;
    return KEY_NONE;
  }

  delay(20);
  KeyCode k2 = decodeAdc(readAvgAdc());
  if (k2 != k) return KEY_NONE;

  if (k != lastStableKey && (millis() - lastEventTime > 90)) {
    lastStableKey = k;
    lastEventTime = millis();
    return k;
  }
  return KEY_NONE;
}

KeyCode readKeyHeld() {
  int raw = readAvgAdc();
  KeyCode k = decodeAdc(raw);
  if (k == KEY_NONE) return KEY_NONE;
  delay(12);
  if (decodeAdc(readAvgAdc()) == k) return k;
  return KEY_NONE;
}

void waitClickRelease() {
  while (decodeAdc(readAvgAdc()) == KEY_CLICK) {
    delay(15);
  }
  delay(25);
}

void setLcdBrightness(uint8_t val) {
  lcdBrightness = val;
  ledcWrite(PWM_BLK_CH, val);
}

void setFlashBrightness(uint8_t val) {
  ledcWrite(PWM_FLASH_CH, val);
}

void sendPowerBankPulse() {
  uint8_t prev = nightBrightness;
  setFlashBrightness(min<int>(255, prev + 90));
  delay(20);
  setFlashBrightness(prev);
}

// ================= BLACK CURSOR & CLOSE [X] BUTTON =================
void drawBlackCursor(int x, int y) {
  tft.fillTriangle(x, y, x, y + 13, x + 9, y + 9, COL_CURSOR_FILL);
  tft.drawTriangle(x, y, x, y + 13, x + 9, y + 9, COL_CURSOR_EDGE);
  tft.drawLine(x + 4, y + 9, x + 8, y + 14, COL_CURSOR_EDGE);
  tft.drawLine(x + 3, y + 9, x + 7, y + 14, COL_CURSOR_FILL);
  drawnCursorX = x;
  drawnCursorY = y;
}

void drawCloseCrossButton(bool highlighted) {
  uint16_t fill = highlighted ? COL_RED : 0x5000;
  uint16_t edge = highlighted ? COL_WHITE : COL_RED;
  tft.fillRoundRect(CLOSE_BTN_X, CLOSE_BTN_Y, CLOSE_BTN_W, CLOSE_BTN_H, 4, fill);
  tft.drawRoundRect(CLOSE_BTN_X, CLOSE_BTN_Y, CLOSE_BTN_W, CLOSE_BTN_H, 4, edge);

  int cx = CLOSE_BTN_X + CLOSE_BTN_W / 2;
  int cy = CLOSE_BTN_Y + CLOSE_BTN_H / 2;
  tft.drawLine(cx - 4, cy - 4, cx + 4, cy + 4, COL_WHITE);
  tft.drawLine(cx + 4, cy - 4, cx - 4, cy + 4, COL_WHITE);
}

bool isCursorOverCloseCross() {
  return (cursorX >= CLOSE_BTN_X - 4 && cursorX <= CLOSE_BTN_X + CLOSE_BTN_W + 2 &&
          cursorY >= CLOSE_BTN_Y - 2 && cursorY <= CLOSE_BTN_Y + CLOSE_BTN_H + 6);
}

// ================= EARLY ANDROID BLUE/CYAN WALLPAPER =================
uint16_t lerp565(uint16_t c1, uint16_t c2, uint8_t t) {
  uint8_t r1 = (c1 >> 11) & 0x1F;
  uint8_t g1 = (c1 >> 5) & 0x3F;
  uint8_t b1 = c1 & 0x1F;

  uint8_t r2 = (c2 >> 11) & 0x1F;
  uint8_t g2 = (c2 >> 5) & 0x3F;
  uint8_t b2 = c2 & 0x1F;

  uint8_t r = r1 + ((int)(r2 - r1) * t) / 255;
  uint8_t g = g1 + ((int)(g2 - g1) * t) / 255;
  uint8_t b = b1 + ((int)(b2 - b1) * t) / 255;

  return (r << 11) | (g << 5) | b;
}

uint16_t getWallpaperColorAt(int x, int y) {
  int bx = (x / 8) * 8;
  int by = (y / 4) * 4;
  int diag = (bx * 150 + by * 170) / (SCREEN_W + SCREEN_H);
  int wave = (int)(sinf(bx * 0.04f) * 18.0f + cosf(by * 0.04f) * 18.0f);
  int mixVal = constrain(diag + wave + 45, 0, 255);

  if (mixVal < 135) {
    return lerp565(COL_SKY_LIGHT, COL_SKY_MID, map(mixVal, 0, 135, 0, 255));
  }
  return lerp565(COL_SKY_MID, COL_BLUE_DEEP, map(mixVal, 135, 255, 0, 255));
}

void drawAndroidBlueCyanWallpaperRegion(int rx, int ry, int rw, int rh) {
  int x0 = max(0, (rx / 8) * 8);
  int y0 = max(0, (ry / 4) * 4);
  int x1 = min(SCREEN_W, rx + rw);
  int y1 = min(SCREEN_H, ry + rh);

  for (int y = y0; y < y1; y += 4) {
    for (int x = x0; x < x1; x += 8) {
      tft.fillRect(x, y, 8, 4, getWallpaperColorAt(x, y));
    }
  }
}

void drawAndroidBlueCyanWallpaper() {
  drawAndroidBlueCyanWallpaperRegion(0, 0, SCREEN_W, SCREEN_H);
}

void drawAppHeaderWithClose(const char* title, uint16_t color) {
  tft.fillScreen(COL_BLACK);
  tft.setTextColor(color);
  tft.setTextSize(2);
  tft.setCursor(10, 6);
  tft.println(title);
  drawCloseCrossButton(onCloseButton);
  tft.drawFastHLine(10, 28, SCREEN_W - 20, color);
}

void drawAppIconArtwork(int appId, int cx, int cy, bool selected) {
  uint16_t accent = selected ? COL_CARD_SEL : COL_CYAN;
  uint16_t warm = COL_YELLOW;

  switch (appId) {
    case 0:
      tft.drawCircle(cx, cy, 10, accent);
      tft.fillCircle(cx, cy, 3, warm);
      for (int a = 0; a < 360; a += 45) {
        float rad = a * 0.0174533f;
        tft.fillCircle(cx + (int)(cosf(rad) * 13.0f), cy + (int)(sinf(rad) * 13.0f), 2, accent);
      }
      break;
    case 1:
      tft.fillRoundRect(cx - 14, cy - 8, 28, 18, 4, COL_WHITE);
      tft.fillRect(cx - 7, cy - 12, 9, 4, warm);
      tft.fillCircle(cx, cy + 1, 6, COL_BLUE_DEEP);
      tft.drawCircle(cx, cy + 1, 6, accent);
      break;
    case 2:
      tft.fillRect(cx - 13, cy - 10, 26, 20, COL_WHITE);
      tft.fillRect(cx - 11, cy - 8, 22, 16, COL_SKY_MID);
      tft.fillCircle(cx + 6, cy - 3, 2, warm);
      tft.fillTriangle(cx - 11, cy + 8, cx - 2, cy - 1, cx + 5, cy + 8, COL_GREEN);
      break;
    case 3:
      tft.fillCircle(cx, cy, 11, COL_WHITE);
      tft.fillCircle(cx - 4, cy - 3, 2, COL_RED);
      tft.fillCircle(cx + 4, cy - 4, 2, COL_GREEN);
      tft.fillCircle(cx + 5, cy + 3, 2, COL_BLUE);
      tft.drawLine(cx - 11, cy + 11, cx + 9, cy - 9, COL_ORANGE);
      break;
    case 4:
      tft.fillRect(cx - 12, cy - 7, 4, 14, COL_WHITE);
      tft.fillRect(cx + 8, cy - 3, 4, 14, accent);
      tft.fillCircle(cx, cy, 4, warm);
      break;
    case 5:
      tft.fillRect(cx - 11, cy + 2, 5, 5, COL_GREEN);
      tft.fillRect(cx - 6, cy + 2, 5, 5, COL_GREEN);
      tft.fillRect(cx - 1, cy + 2, 5, 5, COL_GREEN);
      tft.fillRect(cx - 1, cy - 3, 5, 5, accent);
      tft.fillCircle(cx + 9, cy - 4, 3, COL_RED);
      break;
  }
}

// ================= RYAN MASCOT EASTER EGG ("CONGRATULATIONS!") =================
void drawRyanPopup() {
  tft.fillScreen(COL_BLACK);
  tft.drawRoundRect(12, 10, SCREEN_W - 24, SCREEN_H - 20, 10, COL_CYAN);

  tft.fillRoundRect(68, 24, 54, 62, 10, COL_WHITE);
  tft.fillRoundRect(158, 24, 54, 62, 10, COL_WHITE);
  tft.fillRect(85, 43, 20, 24, COL_BLACK);
  tft.fillRect(175, 43, 20, 24, COL_BLACK);

  tft.setTextColor(COL_YELLOW);
  tft.setTextSize(2);
  tft.setCursor(44, 102);
  tft.println("CONGRATULATIONS!");

  tft.setTextColor(COL_GREEN);
  tft.setTextSize(1);
  tft.setCursor(52, 136);
  tft.println("You found Ryan easter egg!");
  tft.setCursor(55, 152);
  tft.println("System: ALFHA OS 1.0 (ST7789)");

  tft.setTextColor(COL_CYAN);
  tft.setCursor(42, 198);
  tft.println("Press CLICK again to exit popup");
}

void runRyanPopup() {
  currentMode = MODE_RYAN_POPUP;
  drawRyanPopup();
  waitClickRelease();

  while (true) {
    if (pollKeyPressed() == KEY_CLICK) {
      waitClickRelease();
      break;
    }
    delay(25);
  }
  currentMode = MODE_SETTINGS;
}

// ================= NIGHTLIGHT MODE =================
void runNightLight() {
  currentMode = MODE_NIGHTLIGHT;
  setLcdBrightness(0);
  WiFi.mode(WIFI_OFF);
  setFlashBrightness(nightBrightness);
  waitClickRelease();

  unsigned long lastPulse = millis();
  while (true) {
    if (pollKeyPressed() == KEY_CLICK) {
      waitClickRelease();
      break;
    }
    if (antiSleepPulse && (millis() - lastPulse >= 2000)) {
      sendPowerBankPulse();
      lastPulse = millis();
    }
    delay(30);
  }

  setFlashBrightness(0);
  setLcdBrightness(lcdBrightness);
  currentMode = MODE_SETTINGS;
}

// ================= MAIN MENU (3x2 GRID ON 280x240, PARTIAL REDRAW) =================
int hitTestMenuTile(int x, int y) {
  const int cols = 3;
  const int tileW = 82;
  const int tileH = 74;
  const int gapX = 9;
  const int gapY = 8;
  const int startX = 9;
  const int startY = 30;

  for (int i = 0; i < MENU_COUNT; i++) {
    int tx = startX + (i % cols) * (tileW + gapX);
    int ty = startY + (i / cols) * (tileH + gapY);
    if (x >= tx && x <= tx + tileW && y >= ty && y <= ty + tileH) {
      return i;
    }
  }
  return -1;
}

void drawMenuTopBar() {
  tft.fillRect(0, 0, SCREEN_W, 22, COL_BLUE_DEEP);
  tft.drawFastHLine(0, 22, SCREEN_W, COL_CARD_SEL);
  tft.setTextSize(1);
  tft.setTextColor(COL_WHITE);
  tft.setCursor(10, 7);
  tft.print("ALFHA OS 1.0");

  tft.setCursor(192, 7);
  tft.setTextColor(sdReady ? COL_CARD_SEL : COL_ORANGE);
  tft.print(sdReady ? "SD: 1-BIT" : "NO SD");
}

void drawMenuBottomBar() {
  tft.fillRect(0, 218, SCREEN_W, 22, COL_BLUE_DEEP);
  tft.drawFastHLine(0, 218, SCREEN_W, COL_CYAN);
  tft.setTextSize(1);
  tft.setTextColor(COL_WHITE);
  tft.setCursor(10, 225);
  tft.println("Cursor: 4 keys | CLICK: open app");
}

void drawMenuTile(int i) {
  if (i < 0 || i >= MENU_COUNT) return;
  const int cols = 3;
  const int tileW = 82;
  const int tileH = 74;
  const int gapX = 9;
  const int gapY = 8;
  const int startX = 9;
  const int startY = 30;

  int col = i % cols;
  int row = i / cols;
  int x = startX + col * (tileW + gapX);
  int y = startY + row * (tileH + gapY);
  bool sel = (i == menuIndex);

  uint16_t bg = sel ? COL_BLUE_DEEP : COL_CARD_BG;
  uint16_t border = sel ? COL_CARD_SEL : COL_WHITE;

  tft.fillRoundRect(x, y, tileW, tileH, 8, bg);
  tft.drawRoundRect(x, y, tileW, tileH, 8, border);
  if (sel) {
    tft.drawRoundRect(x + 1, y + 1, tileW - 2, tileH - 2, 7, border);
  }

  drawAppIconArtwork(i, x + tileW / 2, y + 26, sel);

  tft.setTextSize(1);
  tft.setTextColor(sel ? COL_CARD_SEL : COL_WHITE);
  int textLen = strlen(menuItems[i]) * 6;
  tft.setCursor(x + (tileW - textLen) / 2, y + 54);
  tft.println(menuItems[i]);
}

void drawMenu() {
  drawAndroidBlueCyanWallpaper();
  drawMenuTopBar();
  for (int i = 0; i < MENU_COUNT; i++) {
    drawMenuTile(i);
  }
  drawMenuBottomBar();
  drawBlackCursor(cursorX, cursorY);
}

void updateMenuCursorOnly(int oldX, int oldY, int oldMenuIdx) {
  int rx = oldX - 1;
  int ry = oldY - 1;
  int rw = 12;
  int rh = 17;

  drawAndroidBlueCyanWallpaperRegion(rx, ry, rw, rh);
  if (ry < 23) drawMenuTopBar();
  if (ry + rh > 217) drawMenuBottomBar();

  for (int i = 0; i < MENU_COUNT; i++) {
    int tx = 9 + (i % 3) * 91;
    int ty = 30 + (i / 3) * 82;
    bool overlapsOld = !(rx + rw < tx || rx > tx + 82 || ry + rh < ty || ry > ty + 74);
    if (overlapsOld || i == oldMenuIdx || i == menuIndex) {
      drawMenuTile(i);
    }
  }
  drawBlackCursor(cursorX, cursorY);
}

void moveCursorGeneric(int step) {
  KeyCode held = readKeyHeld();
  bool moved = false;
  if (held == KEY_UP && cursorY > 24) { cursorY -= step; moved = true; }
  if (held == KEY_DOWN && cursorY < SCREEN_H - 16) { cursorY += step; moved = true; }
  if (held == KEY_LEFT && cursorX > 4) { cursorX -= step; moved = true; }
  if (held == KEY_RIGHT && cursorX < SCREEN_W - 12) { cursorX += step; moved = true; }

  if (moved) {
    bool newClose = isCursorOverCloseCross();
    if (newClose != onCloseButton) {
      onCloseButton = newClose;
      drawCloseCrossButton(onCloseButton);
    }
  }
}

void returnToMenu() {
  onCloseButton = false;
  cursorX = 50;
  cursorY = 58;
  currentMode = MODE_MENU;
  drawMenu();
}

// ================= SETTINGS (PARTIAL REDRAW) =================
void drawSettingsItem(int i) {
  char brightLine[32];
  int pct = map(lcdBrightness, 10, 255, 5, 100);
  snprintf(brightLine, sizeof(brightLine), "LCD BRIGHTNESS: %d%%", pct);

  const char* items[4] = {
    brightLine,
    "VERSION: ALFHA OS 1.0",
    "NIGHTLIGHT MODE",
    "RYAN (SECRET)"
  };

  int y = 38 + i * 36;
  bool sel = (i == settingsIndex);
  tft.fillRect(10, y - 2, SCREEN_W - 20, 29, COL_BLACK);
  if (sel) {
    tft.fillRoundRect(10, y - 2, SCREEN_W - 20, 28, 6, COL_DARKGREEN);
    tft.setTextColor(COL_WHITE);
  } else {
    tft.setTextColor(i == 1 ? COL_CYAN : COL_LIGHTGREY);
  }
  tft.setTextSize(1);
  tft.setCursor(18, y + 8);
  tft.println(items[i]);
}

void drawSettingsFooter() {
  tft.fillRect(10, 214, SCREEN_W - 20, 22, COL_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(COL_WHITE);
  tft.setCursor(14, 218);
  tft.println("Move cursor to [X] + CLICK = return to menu");
}

void drawSettings() {
  drawAppHeaderWithClose("SETTINGS", COL_YELLOW);
  for (int i = 0; i < 4; i++) {
    drawSettingsItem(i);
  }
  drawSettingsFooter();
  drawBlackCursor(cursorX, cursorY);
}

void updateSettingsCursorOnly(int oldX, int oldY) {
  tft.fillRect(oldX - 1, oldY - 1, 12, 17, COL_BLACK);
  if (oldY < 30) {
    tft.setTextColor(COL_YELLOW);
    tft.setTextSize(2);
    tft.setCursor(10, 6);
    tft.println("SETTINGS");
    tft.drawFastHLine(10, 28, SCREEN_W - 20, COL_YELLOW);
    drawCloseCrossButton(onCloseButton);
  }
  for (int i = 0; i < 4; i++) {
    int y = 38 + i * 36;
    if (oldY + 16 >= y - 2 && oldY - 1 <= y + 27) {
      drawSettingsItem(i);
    }
  }
  if (oldY + 16 >= 214) {
    drawSettingsFooter();
  }
  drawBlackCursor(cursorX, cursorY);
}

void handleSettingsLoop() {
  KeyCode ev = pollKeyPressed();
  if (ev == KEY_CLICK) {
    waitClickRelease();
    if (onCloseButton) {
      returnToMenu();
      return;
    }
    int prevIdx = settingsIndex;
    if (cursorY >= 36 && cursorY < 72) settingsIndex = 0;
    else if (cursorY >= 72 && cursorY < 108) settingsIndex = 1;
    else if (cursorY >= 108 && cursorY < 144) settingsIndex = 2;
    else if (cursorY >= 144 && cursorY < 182) settingsIndex = 3;

    if (prevIdx != settingsIndex) {
      drawSettingsItem(prevIdx);
    }

    if (settingsIndex == 0) {
      lcdBrightness = (lcdBrightness >= 230) ? 50 : min<int>(255, lcdBrightness + 50);
      setLcdBrightness(lcdBrightness);
      drawSettingsItem(0);
      drawBlackCursor(cursorX, cursorY);
    } else if (settingsIndex == 1) {
      drawSettingsItem(1);
      drawBlackCursor(cursorX, cursorY);
    } else if (settingsIndex == 2) {
      runNightLight();
      drawSettings();
    } else if (settingsIndex == 3) {
      runRyanPopup();
      drawSettings();
    }
    return;
  }

  int prevX = cursorX, prevY = cursorY;
  moveCursorGeneric(6);
  if (prevX != cursorX || prevY != cursorY) {
    updateSettingsCursorOnly(prevX, prevY);
  }
}

// ================= CAMERA (PARTIAL REDRAW) =================
char camStatusText[48] = "Ready to capture";
uint16_t camStatusColor = COL_GREEN;

void drawCameraButtons() {
  tft.fillRoundRect(14, 56, 114, 30, 6, COL_CARD_BG);
  tft.drawRoundRect(14, 56, 114, 30, 6, COL_CYAN);
  tft.setTextSize(1);
  tft.setCursor(44, 67);
  tft.setTextColor(COL_WHITE);
  tft.println("CAPTURE");

  tft.fillRoundRect(142, 56, 124, 30, 6, COL_CARD_BG);
  tft.drawRoundRect(142, 56, 124, 30, 6, COL_YELLOW);
  tft.setCursor(184, 67);
  tft.setTextColor(COL_YELLOW);
  tft.println("FLASH");
}

void drawCameraStatusBox() {
  tft.fillRect(14, 96, SCREEN_W - 28, 108, COL_BLACK);
  tft.drawRect(14, 96, SCREEN_W - 28, 108, COL_DARKGREY);
  tft.setTextSize(1);
  tft.setCursor(22, 106);
  tft.setTextColor(COL_YELLOW);
  tft.println("CAMERA STATUS:");

  tft.setCursor(22, 128);
  tft.setTextColor(camStatusColor);
  tft.println(camStatusText);
}

void drawCameraScreen(const char* statusMsg, uint16_t statusColor) {
  snprintf(camStatusText, sizeof(camStatusText), "%s", statusMsg);
  camStatusColor = statusColor;

  drawAppHeaderWithClose("CAMERA", COL_CYAN);
  tft.setTextSize(1);
  tft.setTextColor(COL_WHITE);
  tft.setCursor(14, 38);
  tft.println("Point cursor at button and press CLICK:");

  drawCameraButtons();
  drawCameraStatusBox();

  tft.setCursor(14, 222);
  tft.setTextColor(COL_LIGHTGREY);
  tft.println("Exit: point at [X] in top-right + CLICK");

  drawBlackCursor(cursorX, cursorY);
}

void updateCameraCursorOnly(int oldX, int oldY) {
  tft.fillRect(oldX - 1, oldY - 1, 12, 17, COL_BLACK);
  if (oldY < 30) {
    tft.setTextColor(COL_CYAN);
    tft.setTextSize(2);
    tft.setCursor(10, 6);
    tft.println("CAMERA");
    tft.drawFastHLine(10, 28, SCREEN_W - 20, COL_CYAN);
    drawCloseCrossButton(onCloseButton);
  }
  if (oldY < 54 && oldY + 16 >= 36) {
    tft.setTextSize(1);
    tft.setTextColor(COL_WHITE);
    tft.setCursor(14, 38);
    tft.println("Point cursor at button and press CLICK:");
  }
  if (oldY + 16 >= 55 && oldY - 1 <= 87) {
    drawCameraButtons();
  }
  if (oldY + 16 >= 95 && oldY - 1 <= 205) {
    drawCameraStatusBox();
  }
  if (oldY + 16 >= 218) {
    tft.setTextSize(1);
    tft.setCursor(14, 222);
    tft.setTextColor(COL_LIGHTGREY);
    tft.println("Exit: point at [X] in top-right + CLICK");
  }
  drawBlackCursor(cursorX, cursorY);
}

void initCameraApp() {
  if (!cameraReady) {
    drawCameraScreen("Camera init error!", COL_RED);
  } else {
    drawCameraScreen("Ready to capture", COL_GREEN);
  }
}

void takePhoto(bool useFlash) {
  if (!cameraReady) {
    drawCameraScreen("Error: camera not ready!", COL_RED);
    return;
  }
  if (!sdReady) {
    drawCameraScreen("Error: SD card missing!", COL_RED);
    return;
  }

  if (useFlash) {
    setFlashBrightness(255);
    delay(80);
  }

  camera_fb_t* fb = esp_camera_fb_get();
  if (useFlash) {
    setFlashBrightness(0);
  }

  if (!fb) {
    drawCameraScreen("Camera frame error", COL_RED);
    return;
  }

  char path[32];
  snprintf(path, sizeof(path), "/PHOTO_%04d.JPG", photoCounter++);
  File f = SD_MMC.open(path, FILE_WRITE);
  if (f) {
    f.write(fb->buf, fb->len);
    f.close();
    char msg[48];
    snprintf(msg, sizeof(msg), "Saved: %s", path);
    drawCameraScreen(msg, COL_GREEN);
  } else {
    drawCameraScreen("SD write error", COL_RED);
  }
  esp_camera_fb_return(fb);
}

void handleCameraLoop() {
  KeyCode ev = pollKeyPressed();
  if (ev == KEY_CLICK) {
    waitClickRelease();
    if (onCloseButton) {
      returnToMenu();
      return;
    }
    if (cursorX >= 14 && cursorX <= 128 && cursorY >= 56 && cursorY <= 86) {
      takePhoto(false);
      return;
    }
    if (cursorX >= 142 && cursorX <= 266 && cursorY >= 56 && cursorY <= 86) {
      takePhoto(true);
      return;
    }
  }

  int prevX = cursorX, prevY = cursorY;
  moveCursorGeneric(6);
  if (prevX != cursorX || prevY != cursorY) {
    updateCameraCursorOnly(prevX, prevY);
  }
}

// ================= GALLERY + JPG PHOTO VIEWER (TJpg_Decoder) =================
int galleryCount = 0;
int galleryIndex = 0;
char galleryFiles[20][32];
bool galleryViewingPhoto = false;
char viewingPhotoPath[32] = "";

bool endsWithIgnoreCase(const char* str, const char* suffix) {
  size_t lenStr = strlen(str);
  size_t lenSuf = strlen(suffix);
  if (lenStr < lenSuf) return false;
  const char* p = str + (lenStr - lenSuf);
  for (size_t i = 0; i < lenSuf; i++) {
    if (tolower((unsigned char)p[i]) != tolower((unsigned char)suffix[i])) {
      return false;
    }
  }
  return true;
}

void scanGalleryFiles() {
  galleryCount = 0;
  galleryIndex = 0;
  galleryViewingPhoto = false;
  if (!sdReady) return;

  File root = SD_MMC.open("/");
  while (File entry = root.openNextFile()) {
    if (!entry.isDirectory() && galleryCount < 20) {
      const char* nm = entry.name();
      if (nm[0] == '/') snprintf(galleryFiles[galleryCount], 32, "%s", nm);
      else snprintf(galleryFiles[galleryCount], 32, "/%s", nm);
      galleryCount++;
    }
    entry.close();
  }
  root.close();
}

void showJpgPhotoViewer(const char* path) {
  galleryViewingPhoto = true;
  snprintf(viewingPhotoPath, sizeof(viewingPhotoPath), "%s", path);
  onCloseButton = false;

  tft.fillScreen(COL_BLACK);
  drawCloseCrossButton(onCloseButton);

  File f = SD_MMC.open(path, FILE_READ);
  if (!f) {
    tft.setTextSize(1);
    tft.setTextColor(COL_RED);
    tft.setCursor(14, 48);
    tft.println("Cannot open JPG file:");
    tft.setCursor(14, 64);
    tft.println(path);
    tft.setCursor(14, 224);
    tft.setTextColor(COL_WHITE);
    tft.println("Point at [X] + CLICK = back to list");
    return;
  }

  uint16_t jpgW = 0, jpgH = 0;
  TJpgDec.getFsJpgSize(&jpgW, &jpgH, sdJpgReadCallback, &f);

  uint8_t scale = 1;
  while ((jpgW / scale > SCREEN_W) || (jpgH / scale > (SCREEN_H - 30))) {
    if (scale >= 8) break;
    scale *= 2;
  }
  TJpgDec.setJpgScale(scale);

  int16_t outW = jpgW / scale;
  int16_t outH = jpgH / scale;
  int16_t posX = max<int16_t>(0, (SCREEN_W - outW) / 2);
  int16_t posY = max<int16_t>(28, 28 + ((SCREEN_H - 28 - outH) / 2));

  JRESULT res = TJpgDec.drawFsJpg(posX, posY, sdJpgReadCallback, &f);
  f.close();

  drawCloseCrossButton(onCloseButton);

  if (res != JDR_OK) {
    tft.setTextSize(1);
    tft.setTextColor(COL_RED);
    tft.setCursor(14, 48);
    tft.print("JPG decode error: ");
    tft.println((int)res);
  }

  tft.fillRect(0, 220, SCREEN_W, 20, COL_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(COL_WHITE);
  tft.setCursor(10, 225);
  tft.print(path);
  tft.print(" | [X] + CLICK = back");
}

void drawGalleryContent() {
  tft.fillRect(10, 32, SCREEN_W - 20, 204, COL_BLACK);
  tft.setTextSize(1);

  if (!sdReady) {
    tft.setTextColor(COL_RED);
    tft.setCursor(14, 42);
    tft.println("SD card not mounted");
    return;
  }

  if (galleryCount == 0) {
    tft.setTextColor(COL_YELLOW);
    tft.setCursor(14, 42);
    tft.println("No files found on SD card");
    tft.setCursor(14, 58);
    tft.println("Take a photo in CAMERA or save art in PAINT.");
    return;
  }

  int startIdx = max(0, galleryIndex - 4);
  int endIdx = min(galleryCount, startIdx + 8);

  for (int i = startIdx; i < endIdx; i++) {
    int y = 36 + (i - startIdx) * 18;
    bool sel = (i == galleryIndex);
    if (sel) {
      tft.fillRect(10, y - 2, SCREEN_W - 20, 15, COL_NAVY);
      tft.setTextColor(COL_WHITE);
    } else {
      tft.setTextColor(COL_LIGHTGREY);
    }
    tft.setCursor(14, y + 2);
    tft.print(galleryFiles[i]);

    File f = SD_MMC.open(galleryFiles[i]);
    if (f) {
      tft.print(" [");
      tft.print(f.size() / 1024);
      tft.print("KB]");
      f.close();
    }
  }

  tft.drawRect(14, 184, SCREEN_W - 28, 30, COL_DARKGREY);
  tft.setCursor(20, 190);
  tft.setTextColor(COL_CYAN);
  tft.print("File: ");
  tft.println(galleryFiles[galleryIndex]);

  tft.setCursor(20, 202);
  tft.setTextColor(COL_GREEN);
  File selFile = SD_MMC.open(galleryFiles[galleryIndex]);
  if (selFile) {
    tft.print("Size: ");
    tft.print(selFile.size());
    tft.print(" bytes");
    selFile.close();
  }

  tft.setCursor(14, 224);
  tft.setTextColor(COL_WHITE);
  tft.println("CLICK JPG to view | [X] + CLICK = exit");
}

void drawGalleryScreen() {
  galleryViewingPhoto = false;
  drawAppHeaderWithClose("GALLERY", COL_MAGENTA);
  drawGalleryContent();
  drawBlackCursor(cursorX, cursorY);
}

void updateGalleryCursorOnly(int oldX, int oldY) {
  if (galleryViewingPhoto) {
    if (oldX >= 0 && oldY >= 0) {
      tft.fillRect(oldX - 1, oldY - 1, 12, 17, COL_BLACK);
      File f = SD_MMC.open(viewingPhotoPath, FILE_READ);
      if (f) {
        uint16_t jpgW = 0, jpgH = 0;
        TJpgDec.getFsJpgSize(&jpgW, &jpgH, sdJpgReadCallback, &f);
        uint8_t scale = 1;
        while ((jpgW / scale > SCREEN_W) || (jpgH / scale > (SCREEN_H - 30))) {
          if (scale >= 8) break;
          scale *= 2;
        }
        TJpgDec.setJpgScale(scale);
        int16_t outW = jpgW / scale;
        int16_t outH = jpgH / scale;
        int16_t posX = max<int16_t>(0, (SCREEN_W - outW) / 2);
        int16_t posY = max<int16_t>(28, 28 + ((SCREEN_H - 28 - outH) / 2));
        TJpgDec.drawFsJpg(posX, posY, sdJpgReadCallback, &f);
        f.close();
      }
      drawCloseCrossButton(onCloseButton);
      tft.fillRect(0, 220, SCREEN_W, 20, COL_BLACK);
      tft.setTextSize(1);
      tft.setTextColor(COL_WHITE);
      tft.setCursor(10, 225);
      tft.print(viewingPhotoPath);
      tft.print(" | [X] + CLICK = back");
    }
    drawBlackCursor(cursorX, cursorY);
    return;
  }

  tft.fillRect(oldX - 1, oldY - 1, 12, 17, COL_BLACK);
  if (oldY < 30) {
    tft.setTextColor(COL_MAGENTA);
    tft.setTextSize(2);
    tft.setCursor(10, 6);
    tft.println("GALLERY");
    tft.drawFastHLine(10, 28, SCREEN_W - 20, COL_MAGENTA);
    drawCloseCrossButton(onCloseButton);
  } else {
    drawGalleryContent();
  }
  drawBlackCursor(cursorX, cursorY);
}

void initGalleryApp() {
  scanGalleryFiles();
  drawGalleryScreen();
}

void handleGalleryLoop() {
  KeyCode ev = pollKeyPressed();
  if (ev == KEY_CLICK) {
    waitClickRelease();
    if (onCloseButton) {
      if (galleryViewingPhoto) {
        drawGalleryScreen();
      } else {
        returnToMenu();
      }
      return;
    }

    if (!galleryViewingPhoto && galleryCount > 0 && cursorY >= 34 && cursorY <= 178) {
      int row = (cursorY - 34) / 18;
      int startIdx = max(0, galleryIndex - 4);
      int picked = startIdx + row;
      if (picked >= 0 && picked < galleryCount) {
        bool alreadySelected = (picked == galleryIndex);
        galleryIndex = picked;
        if (alreadySelected && endsWithIgnoreCase(galleryFiles[galleryIndex], ".jpg")) {
          showJpgPhotoViewer(galleryFiles[galleryIndex]);
          drawBlackCursor(cursorX, cursorY);
        } else {
          drawGalleryContent();
          drawBlackCursor(cursorX, cursorY);
        }
      }
    } else if (!galleryViewingPhoto && galleryCount > 0 &&
               endsWithIgnoreCase(galleryFiles[galleryIndex], ".jpg")) {
      showJpgPhotoViewer(galleryFiles[galleryIndex]);
      drawBlackCursor(cursorX, cursorY);
    }
    return;
  }

  int prevX = cursorX, prevY = cursorY;
  moveCursorGeneric(6);
  if (prevX != cursorX || prevY != cursorY) {
    updateGalleryCursorOnly(prevX, prevY);
  }
}

// ================= PAINT (RAM/PSRAM BUFFER + NO READPIXEL + CLEAN CURSOR) =================
void clearPaintBuffer() {
  if (!paintBuffer) return;
  memset(paintBuffer, 7, CANVAS_W * CANVAS_H); // 7 = COL_WHITE
}

void paintDotToBufferAndScreen(int cx, int cy, int radius, uint8_t colorIdx) {
  uint16_t col = paintPalette[colorIdx];
  int minX = max(0, (cx - CANVAS_X) - radius);
  int maxX = min(CANVAS_W - 1, (cx - CANVAS_X) + radius);
  int minY = max(0, (cy - CANVAS_Y) - radius);
  int maxY = min(CANVAS_H - 1, (cy - CANVAS_Y) + radius);

  for (int y = minY; y <= maxY; y++) {
    int dy = (CANVAS_Y + y) - cy;
    for (int x = minX; x <= maxX; x++) {
      int dx = (CANVAS_X + x) - cx;
      if (dx * dx + dy * dy <= radius * radius) {
        if (paintBuffer) {
          paintBuffer[y * CANVAS_W + x] = colorIdx;
        }
        tft.drawPixel(CANVAS_X + x, CANVAS_Y + y, col);
      }
    }
  }
}

void drawPaintCanvasRegion(int rx, int ry, int rw, int rh) {
  int x0 = max(CANVAS_X, rx);
  int y0 = max(CANVAS_Y, ry);
  int x1 = min(CANVAS_X + CANVAS_W, rx + rw);
  int y1 = min(CANVAS_Y + CANVAS_H, ry + rh);

  if (x0 >= x1 || y0 >= y1) return;

  if (!paintBuffer) {
    tft.fillRect(x0, y0, x1 - x0, y1 - y0, COL_WHITE);
    return;
  }

  for (int y = y0; y < y1; y++) {
    int by = y - CANVAS_Y;
    for (int x = x0; x < x1; x++) {
      int bx = x - CANVAS_X;
      uint8_t idx = paintBuffer[by * CANVAS_W + bx];
      if (idx >= PALETTE_SIZE) idx = 7;
      tft.drawPixel(x, y, paintPalette[idx]);
    }
  }
}

void drawPaintPaletteBar() {
  int boxX = 188;
  int startY = 38;
  int boxW = 80;
  int boxH = 16;

  for (int i = 0; i < PALETTE_SIZE; i++) {
    int y = startY + i * 19;
    tft.fillRect(boxX, y, boxW, boxH, paintPalette[i]);
    uint16_t borderCol = (i == paintColorIdx) ? COL_CYAN : COL_DARKGREY;
    tft.drawRect(boxX - 1, y - 1, boxW + 2, boxH + 2, borderCol);
  }
}

void drawPaintSaveButton() {
  int btnX = 10;
  int btnY = 192;
  int btnW = 168;
  int btnH = 24;

  bool hoverSave = (cursorX >= btnX && cursorX <= btnX + btnW && cursorY >= btnY && cursorY <= btnY + btnH);
  tft.fillRoundRect(btnX, btnY, btnW, btnH, 5, hoverSave ? COL_DARKGREEN : COL_NAVY);
  tft.drawRoundRect(btnX, btnY, btnW, btnH, 5, COL_GREEN);

  tft.setTextSize(1);
  tft.setTextColor(COL_WHITE);
  tft.setCursor(68, btnY + 8);
  tft.println("SAVE");
}

void drawPaintStatus(const char* txt, uint16_t col) {
  tft.fillRect(10, 220, SCREEN_W - 20, 18, COL_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(col);
  tft.setCursor(12, 225);
  tft.println(txt);
}

void savePaintToSD() {
  if (!sdReady) {
    drawPaintStatus("No SD card!", COL_RED);
    return;
  }
  if (!paintBuffer) {
    drawPaintStatus("Canvas buffer error!", COL_RED);
    return;
  }

  char path[32];
  snprintf(path, sizeof(path), "/PAINT_%03d.TXT", paintSaveCounter++);
  File f = SD_MMC.open(path, FILE_WRITE);
  if (!f) {
    drawPaintStatus("SD write error!", COL_RED);
    return;
  }

  f.print("ALFHAPAINT ");
  f.print(CANVAS_W);
  f.print(" ");
  f.println(CANVAS_H);

  for (int y = 0; y < CANVAS_H; y++) {
    for (int x = 0; x < CANVAS_W; x++) {
      uint8_t idx = paintBuffer[y * CANVAS_W + x];
      if (idx >= PALETTE_SIZE) idx = 7;
      f.print(paintPalette[idx]);
      f.print(x < CANVAS_W - 1 ? ',' : '\n');
    }
  }
  f.close();

  char msg[48];
  snprintf(msg, sizeof(msg), "Saved: %s", path);
  drawPaintStatus(msg, COL_GREEN);
}

void erasePaintCursorTrail(int oldX, int oldY) {
  int rx = oldX - 1;
  int ry = oldY - 1;
  int rw = 12;
  int rh = 17;

  tft.fillRect(rx, ry, rw, rh, COL_BLACK);
  if (ry < 30) {
    tft.setTextColor(COL_ORANGE);
    tft.setTextSize(2);
    tft.setCursor(10, 6);
    tft.println("PAINT");
    tft.drawFastHLine(10, 28, SCREEN_W - 20, COL_ORANGE);
    drawCloseCrossButton(onCloseButton);
  }
  tft.drawRect(CANVAS_X - 1, CANVAS_Y - 1, CANVAS_W + 2, CANVAS_H + 2, COL_WHITE);
  drawPaintCanvasRegion(rx, ry, rw, rh);

  if (rx + rw >= 186) {
    drawPaintPaletteBar();
  }
  if (ry + rh >= 190 && ry <= 218) {
    drawPaintSaveButton();
  }
}

void initPaintApp() {
  paintColorIdx = 0;
  cursorX = CANVAS_X + CANVAS_W / 2;
  cursorY = CANVAS_Y + CANVAS_H / 2;
  onCloseButton = false;

  clearPaintBuffer();

  drawAppHeaderWithClose("PAINT", COL_ORANGE);
  tft.fillRect(CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H, COL_WHITE);
  tft.drawRect(CANVAS_X - 1, CANVAS_Y - 1, CANVAS_W + 2, CANVAS_H + 2, COL_WHITE);

  drawPaintPaletteBar();
  drawPaintSaveButton();
  drawPaintStatus("Color: RED", COL_CYAN);
  drawBlackCursor(cursorX, cursorY);
}

void handlePaintLoop() {
  KeyCode ev = pollKeyPressed();
  if (ev == KEY_CLICK) {
    waitClickRelease();
    if (onCloseButton) {
      returnToMenu();
      return;
    }
    int boxX = 188, startY = 38, boxW = 80, boxH = 16;
    if (cursorX >= boxX - 2 && cursorX <= boxX + boxW + 2) {
      for (int i = 0; i < PALETTE_SIZE; i++) {
        int y = startY + i * 19;
        if (cursorY >= y - 2 && cursorY <= y + boxH + 2) {
          paintColorIdx = i;
          drawPaintPaletteBar();
          char buf[48];
          snprintf(buf, sizeof(buf), "Color: %s", colorNames[paintColorIdx]);
          drawPaintStatus(buf, COL_CYAN);
          drawBlackCursor(cursorX, cursorY);
          return;
        }
      }
    }
    if (cursorX >= 10 && cursorX <= 178 && cursorY >= 192 && cursorY <= 216) {
      savePaintToSD();
      drawBlackCursor(cursorX, cursorY);
      return;
    }
    if (cursorX >= CANVAS_X + 2 && cursorX <= CANVAS_X + CANVAS_W - 2 &&
        cursorY >= CANVAS_Y + 2 && cursorY <= CANVAS_Y + CANVAS_H - 2) {
      paintDotToBufferAndScreen(cursorX, cursorY, 3, paintColorIdx);
      drawBlackCursor(cursorX, cursorY);
    }
    return;
  }

  int prevX = cursorX, prevY = cursorY;
  moveCursorGeneric(4);
  if (prevX != cursorX || prevY != cursorY) {
    erasePaintCursorTrail(prevX, prevY);
    if (decodeAdc(readAvgAdc()) == KEY_CLICK &&
        cursorX >= CANVAS_X + 2 && cursorX <= CANVAS_X + CANVAS_W - 2 &&
        cursorY >= CANVAS_Y + 2 && cursorY <= CANVAS_Y + CANVAS_H - 2) {
      paintDotToBufferAndScreen(cursorX, cursorY, 3, paintColorIdx);
    }
    drawPaintSaveButton();
    drawBlackCursor(cursorX, cursorY);
  }
}

// ================= PING PONG (280x240, IMMEDIATE [X] EXIT, NO FIELD FLICKER) =================
void drawPongScore() {
  tft.fillRect(160, 32, 105, 14, COL_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(COL_WHITE);
  tft.setCursor(165, 34);
  tft.print("Score: ");
  tft.print(pongScore);
}

void initPongApp() {
  paddleY = 95;
  prevPaddleY = 95;
  ballX = 140;
  ballY = 120;
  prevBallX = 140;
  prevBallY = 120;
  ballVX = 4;
  ballVY = 3;
  pongScore = 0;
  lastPongTick = millis();
  onCloseButton = false;

  drawAppHeaderWithClose("PING PONG", COL_GREEN);
  tft.fillRect(16, paddleY, 8, 42, COL_CYAN);
  tft.fillCircle(ballX, ballY, 5, COL_YELLOW);
  drawPongScore();

  tft.setTextSize(1);
  tft.setTextColor(COL_WHITE);
  tft.setCursor(14, 225);
  tft.println("Up/Down: paddle | CLICK: exit [X]");
}

void handlePongLoop() {
  KeyCode ev = pollKeyPressed();
  if (ev == KEY_CLICK) {
    waitClickRelease();
    onCloseButton = true;
    drawCloseCrossButton(true);
    delay(80);
    returnToMenu();
    return;
  }

  KeyCode held = readKeyHeld();
  if (held == KEY_UP && paddleY > 34) paddleY -= 5;
  if (held == KEY_DOWN && paddleY < 172) paddleY += 5;

  if (millis() - lastPongTick > 28) {
    lastPongTick = millis();

    if (prevPaddleY != paddleY) {
      tft.fillRect(16, prevPaddleY, 8, 42, COL_BLACK);
      prevPaddleY = paddleY;
    }
    tft.fillCircle(prevBallX, prevBallY, 5, COL_BLACK);

    ballX += ballVX;
    ballY += ballVY;

    if (ballY <= 36 || ballY >= 210) ballVY = -ballVY;
    if (ballX >= 262) ballVX = -ballVX;

    bool scoreChanged = false;
    if (ballX <= 28 && ballY >= paddleY && ballY <= paddleY + 42 && ballVX < 0) {
      ballVX = -ballVX;
      pongScore++;
      scoreChanged = true;
    }

    if (ballX < 12) {
      ballX = 140;
      ballY = 120;
      ballVX = 4;
      pongScore = 0;
      scoreChanged = true;
    }

    tft.fillRect(16, paddleY, 8, 42, COL_CYAN);
    tft.fillCircle(ballX, ballY, 5, COL_YELLOW);
    prevBallX = ballX;
    prevBallY = ballY;

    if (scoreChanged || (ballX >= 150 && ballY <= 52)) {
      drawPongScore();
    }
  }
}

// ================= SNAKE (280x240, IMMEDIATE [X] EXIT, SELF-COLLISION + NO FLICKER) =================
void drawSnakeScore() {
  tft.fillRect(160, 32, 105, 14, COL_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(COL_WHITE);
  tft.setCursor(165, 34);
  tft.print("Score: ");
  tft.print(snakeScore);
}

void spawnSnakeFood() {
  bool valid = false;
  while (!valid) {
    foodX = random(2, 26) * 10;
    foodY = random(5, 20) * 10;
    valid = true;
    for (int i = 0; i < snakeLen; i++) {
      if (snakeX[i] == foodX && snakeY[i] == foodY) {
        valid = false;
        break;
      }
    }
  }
  tft.fillRect(foodX, foodY, 8, 8, COL_RED);
}

void initSnakeApp() {
  snakeLen = 4;
  snakeDirX = 1;
  snakeDirY = 0;
  snakeScore = 0;
  onCloseButton = false;
  for (int i = 0; i < snakeLen; i++) {
    snakeX[i] = 90 - i * 10;
    snakeY[i] = 110;
  }
  lastSnakeTick = millis();

  drawAppHeaderWithClose("SNAKE", COL_GREEN);
  for (int i = 0; i < snakeLen; i++) {
    tft.fillRect(snakeX[i], snakeY[i], 8, 8, (i == 0) ? COL_GREEN : COL_CYAN);
  }
  spawnSnakeFood();
  drawSnakeScore();

  tft.setTextSize(1);
  tft.setTextColor(COL_WHITE);
  tft.setCursor(14, 225);
  tft.println("Keys: steer | CLICK: exit [X]");
}

void handleSnakeLoop() {
  KeyCode ev = pollKeyPressed();
  if (ev == KEY_CLICK) {
    waitClickRelease();
    onCloseButton = true;
    drawCloseCrossButton(true);
    delay(80);
    returnToMenu();
    return;
  }

  KeyCode held = readKeyHeld();
  if (held == KEY_UP && snakeDirY != 1) { snakeDirX = 0; snakeDirY = -1; }
  else if (held == KEY_DOWN && snakeDirY != -1) { snakeDirX = 0; snakeDirY = 1; }
  else if (held == KEY_LEFT && snakeDirX != 1) { snakeDirX = -1; snakeDirY = 0; }
  else if (held == KEY_RIGHT && snakeDirX != -1) { snakeDirX = 1; snakeDirY = 0; }

  if (millis() - lastSnakeTick > 140) {
    lastSnakeTick = millis();

    int nextX = snakeX[0] + snakeDirX * 10;
    int nextY = snakeY[0] + snakeDirY * 10;

    if (nextX < 10 || nextX > 260 || nextY < 34 || nextY > 205) {
      initSnakeApp();
      return;
    }

    for (int i = 0; i < snakeLen; i++) {
      if (snakeX[i] == nextX && snakeY[i] == nextY) {
        initSnakeApp();
        return;
      }
    }

    int tailX = snakeX[snakeLen - 1];
    int tailY = snakeY[snakeLen - 1];
    bool ateFood = (abs(nextX - foodX) < 10 && abs(nextY - foodY) < 10);

    if (ateFood && snakeLen < MAX_SNAKE_LEN) {
      snakeLen++;
      snakeScore++;
    } else {
      tft.fillRect(tailX, tailY, 8, 8, COL_BLACK);
    }

    tft.fillRect(snakeX[0], snakeY[0], 8, 8, COL_CYAN);

    for (int i = snakeLen - 1; i > 0; i--) {
      snakeX[i] = snakeX[i - 1];
      snakeY[i] = snakeY[i - 1];
    }
    snakeX[0] = nextX;
    snakeY[0] = nextY;

    tft.fillRect(snakeX[0], snakeY[0], 8, 8, COL_GREEN);

    if (ateFood) {
      spawnSnakeFood();
      drawSnakeScore();
    } else if (nextX >= 150 && nextY <= 50) {
      drawSnakeScore();
    }
  }
}

// ================= SETUP & LOOP =================
void setup() {
  Serial.begin(115200);
  WiFi.mode(WIFI_OFF);
  randomSeed(esp_random());

  analogReadResolution(12);
  pinMode(PIN_AD_KEY, INPUT);

  ledcSetup(PWM_FLASH_CH, PWM_FREQ, PWM_RES);
  ledcAttachPin(PIN_FLASH_LED, PWM_FLASH_CH);
  setFlashBrightness(0);

  ledcSetup(PWM_BLK_CH, PWM_FREQ, PWM_RES);
  ledcAttachPin(PIN_LCD_BLK, PWM_BLK_CH);
  setLcdBrightness(lcdBrightness);

  size_t bufSize = CANVAS_W * CANVAS_H;
  if (psramFound()) {
    paintBuffer = (uint8_t*)ps_malloc(bufSize);
  }
  if (!paintBuffer) {
    paintBuffer = (uint8_t*)malloc(bufSize);
  }
  clearPaintBuffer();

  // 1-bit microSD mode frees GPIO 4 for flashlight / nightlight LED
  sdReady = SD_MMC.begin("/sdcard", true);
  initSdCounters();

  // Camera initialization for ESP32-CAM
  cameraReady = initCameraHardware();

  tft.init(240, 280);
  tft.setRotation(1);

  TJpgDec.setCallback(tjpgPushCallback);
  TJpgDec.setSwapBytes(true);

  drawMenu();
}

void loop() {
  switch (currentMode) {
    case MODE_MENU: {
      KeyCode ev = pollKeyPressed();
      if (ev == KEY_CLICK) {
        waitClickRelease();
        int picked = hitTestMenuTile(cursorX, cursorY);
        if (picked >= 0) menuIndex = picked;

        if (menuIndex == 0) {
          currentMode = MODE_SETTINGS;
          settingsIndex = 0;
          onCloseButton = false;
          drawSettings();
        } else if (menuIndex == 1) {
          currentMode = MODE_CAMERA;
          onCloseButton = false;
          initCameraApp();
        } else if (menuIndex == 2) {
          currentMode = MODE_GALLERY;
          onCloseButton = false;
          initGalleryApp();
        } else if (menuIndex == 3) {
          currentMode = MODE_PAINT;
          onCloseButton = false;
          initPaintApp();
        } else if (menuIndex == 4) {
          currentMode = MODE_PONG;
          onCloseButton = false;
          initPongApp();
        } else if (menuIndex == 5) {
          currentMode = MODE_SNAKE;
          onCloseButton = false;
          initSnakeApp();
        }
        return;
      }

      int prevX = cursorX, prevY = cursorY;
      int prevMenu = menuIndex;
      moveCursorGeneric(6);
      if (prevX != cursorX || prevY != cursorY) {
        int hit = hitTestMenuTile(cursorX, cursorY);
        if (hit >= 0) menuIndex = hit;
        updateMenuCursorOnly(prevX, prevY, prevMenu);
      }
      break;
    }

    case MODE_SETTINGS:
      handleSettingsLoop();
      break;
    case MODE_CAMERA:
      handleCameraLoop();
      break;
    case MODE_GALLERY:
      handleGalleryLoop();
      break;
    case MODE_PAINT:
      handlePaintLoop();
      break;
    case MODE_PONG:
      handlePongLoop();
      break;
    case MODE_SNAKE:
      handleSnakeLoop();
      break;
    case MODE_NIGHTLIGHT:
    case MODE_RYAN_POPUP:
      break;
  }
}
