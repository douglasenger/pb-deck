// PB Deck firmware - CrowPanel 7.0 (DIS08070H V3.0) as a Bitfocus Companion Satellite surface.
// 4 x 8 buttons; each one is drawn inside one window of the PB Deck v2 bezel.
// Companion sends KEY-STATE (colour, text colour, text); touches go back as KEY-PRESS.

#include <Wire.h>
#include <PCA9557.h>
#include <LovyanGFX.hpp>
#include <lgfx/v1/platforms/esp32s3/Panel_RGB.hpp>
#include <lgfx/v1/platforms/esp32s3/Bus_RGB.hpp>
#include <TAMC_GT911.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include "mbedtls/base64.h"
#include "esp_cache.h"
#include "pb_logo.h"

// ---------------- settings ----------------
const char* COMPANION_IP   = "192.168.6.42";
const uint16_t COMPANION_PORT = 16622;
const char* PRODUCT_NAME   = "PB Deck";
// Fine alignment with the bezel grid (pixels; + moves buttons right / down)
const int OFFSET_X = 0;
const int OFFSET_Y = 0;

#define TFT_BL 2

class LGFX : public lgfx::LGFX_Device {
public:
  lgfx::Bus_RGB _bus_instance;
  lgfx::Panel_RGB _panel_instance;
  LGFX() {
    auto b = _bus_instance.config();
    b.panel = &_panel_instance;
    const int8_t d[16] = {15, 7, 6, 5, 4, 9, 46, 3, 8, 16, 1, 14, 21, 47, 48, 45};
    memcpy(b.pin_data, d, sizeof(d));
    b.pin_henable = 41; b.pin_vsync = 40; b.pin_hsync = 39; b.pin_pclk = 0;
    b.freq_write = 16000000;   // lowered from 24 MHz: stops flicker when Wi-Fi is active
    b.hsync_polarity = 0; b.hsync_front_porch = 40; b.hsync_pulse_width = 48; b.hsync_back_porch = 40;
    b.vsync_polarity = 0; b.vsync_front_porch = 1;  b.vsync_pulse_width = 31; b.vsync_back_porch = 13;
    b.pclk_active_neg = 1; b.de_idle_high = 0; b.pclk_idle_high = 0;
    _bus_instance.config(b);
    auto p = _panel_instance.config();
    p.memory_width = 800; p.memory_height = 480; p.panel_width = 800; p.panel_height = 480;
    _panel_instance.config(p);
    _panel_instance.setBus(&_bus_instance);
    setPanel(&_panel_instance);
  }
};

LGFX lcd;
PCA9557 Out;
TAMC_GT911 ts(19, 20, -1, -1, 800, 480);
WiFiClient client;

const int COLS = 8, ROWS = 4, NKEYS = 32, CELL_W = 100, CELL_H = 120;
// bezel ribs in pixels (2.4 mm): full rib on the outer edge, half rib between buttons, + 1 px margin
const int RIB_X = 13, RIB_Y = 14;

struct Key {
  uint32_t bg = 0x000000;
  uint32_t fg = 0xFFFFFF;
  String text = "";
  bool pressed = false;   // Companion's pressed state
  bool hasBmp = false;    // Companion sent a picture for this key
  bool dirty = true;
};
Key keys[NKEYS];
// Companion's rendered button pictures (72x72), kept as RGB565 in PSRAM.
// Used only for keys with no text (e.g. the 1/2/3 Tail Air image buttons).
const int BMP = 72;
uint16_t* bmps[NKEYS] = { nullptr };
String deviceId;
bool connected = false;
uint32_t lastPing = 0, lastRx = 0, lastConnTry = 0;
int touchKey = -1;
uint32_t touchStart = 0;

// ---------- drawing helpers ----------
void fixBytes(int x, int y, int w, int h) {
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > 800) w = 800 - x;
  if (y + h > 480) h = 480 - y;
  if (w <= 0 || h <= 0) return;
  uint16_t* fb = (uint16_t*)lcd._bus_instance.getFrameBuffer(0);
  for (int yy = y; yy < y + h; yy++) {
    uint16_t* row = fb + yy * 800 + x;
    for (int xx = 0; xx < w; xx++) row[xx] = (row[xx] >> 8) | (row[xx] << 8);
  }
}

// Push just the changed rectangle out of the CPU cache to PSRAM, row by row.
// (The old present() re-flushed the whole 768 KB frame and waited for vsync on every
//  button press - that burst of PSRAM traffic starved the display and caused flicker.)
void flushRect(int x, int y, int w, int h) {
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > 800) w = 800 - x;
  if (y + h > 480) h = 480 - y;
  if (w <= 0 || h <= 0) return;
  uint16_t* fb = (uint16_t*)lcd._bus_instance.getFrameBuffer(0);
  for (int yy = y; yy < y + h; yy++)
    esp_cache_msync(fb + yy * 800 + x, w * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}
void present() { flushRect(0, 0, 800, 480); }

uint16_t c565(uint32_t rgb) { return lcd.color565((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255); }

void tileRect(int i, int& x, int& y, int& w, int& h) {
  int c = i % COLS, r = i / COLS;
  int l = (c == 0) ? RIB_X : RIB_X / 2 + 1;
  int rr = (c == COLS - 1) ? RIB_X : RIB_X / 2 + 1;
  int t = (r == 0) ? RIB_Y : RIB_Y / 2 + 1;
  int b = (r == ROWS - 1) ? RIB_Y : RIB_Y / 2 + 1;
  x = c * CELL_W + l + OFFSET_X;
  y = r * CELL_H + t + OFFSET_Y;
  w = CELL_W - l - rr;
  h = CELL_H - t - b;
}

extern LGFX_Sprite tile;
// word-wrap text into lines that fit width w with the current font
int wrapLines(const String& text, int w, String* lines, int maxLines) {
  int n = 0;
  String para = text; para.replace("\r", "");
  int start = 0;
  while (start <= (int)para.length() && n < maxLines) {
    int nl = para.indexOf('\n', start);
    String seg = nl < 0 ? para.substring(start) : para.substring(start, nl);
    // greedy wrap of this paragraph
    String line = "";
    int p = 0;
    while (p <= (int)seg.length()) {
      int sp = seg.indexOf(' ', p);
      String word = sp < 0 ? seg.substring(p) : seg.substring(p, sp);
      String trial = line.length() ? line + " " + word : word;
      if (tile.textWidth(trial) <= w || line.length() == 0) {
        line = trial;
      } else {
        if (n < maxLines) lines[n++] = line;
        line = word;
      }
      if (sp < 0) break;
      p = sp + 1;
    }
    if (n < maxLines) lines[n++] = line;
    if (nl < 0) break;
    start = nl + 1;
  }
  return n;
}

// Each key is painted into a small sprite in fast internal SRAM, then copied to the PSRAM
// framebuffer in ONE pass (byte-swap done on the way). Painting straight into PSRAM took
// several read/write passes per key and starved the display -> flicker, worst on page changes.
LGFX_Sprite tile(&lcd);
bool tileReady = false;

uint16_t blend565(uint32_t bg, uint32_t fg, uint8_t a) {
  uint8_t r = (((bg >> 16) & 255) * (255 - a) + ((fg >> 16) & 255) * a) / 255;
  uint8_t g = (((bg >> 8) & 255) * (255 - a) + ((fg >> 8) & 255) * a) / 255;
  uint8_t b = ((bg & 255) * (255 - a) + (fg & 255) * a) / 255;
  return lcd.color565(r, g, b);
}

// draw an alpha-mask logo; target is either the tile sprite or the screen
template <typename T>
void drawLogo(T& dst, const uint8_t* mask, int lw, int lh, int x0, int y0, uint32_t bg, uint32_t fg) {
  for (int yy = 0; yy < lh; yy++)
    for (int xx = 0; xx < lw; xx++) {
      uint8_t a = mask[yy * lw + xx];
      if (a) dst.drawPixel(x0 + xx, y0 + yy, blend565(bg, fg, a));
    }
}

void drawKey(int i) {
  int x, y, w, h; tileRect(i, x, y, w, h);
  if (!tileReady) {
    tile.setPsram(false); tile.setColorDepth(16);
    tileReady = tile.createSprite(CELL_W, CELL_H) != nullptr;
    if (!tileReady) return;
  }
  Key& k = keys[i];
  bool empty = (k.bg == 0 && k.text.length() == 0);
  uint16_t bg = empty ? lcd.color565(22, 22, 24) : c565(k.bg);
  bool local = (touchKey == i);
  tile.fillRect(0, 0, w, h, bg);
  if (k.bg == 0 && !empty) tile.drawRect(0, 0, w, h, lcd.color565(60, 60, 66));
  if (local || k.pressed) {
    tile.drawRect(0, 0, w, h, TFT_WHITE);
    tile.drawRect(1, 1, w - 2, h - 2, TFT_WHITE);
    tile.drawRect(2, 2, w - 4, h - 4, TFT_WHITE);
  }
  if (i == NKEYS - 1 && k.bg == 0 && !k.text.length()) {   // PB shield on the empty corner key (hold 10 s = Wi-Fi setup)
    tile.fillRect(0, 0, w, h, lcd.color565(30, 34, 42));
    drawLogo(tile, PB_LOGO_72, PB_LOGO_72_W, PB_LOGO_72_H, (w - PB_LOGO_72_W) / 2, (h - PB_LOGO_72_H) / 2, 0x1E222A, 0xC8CCD4);
  } else if (!k.text.length() && k.hasBmp && bmps[i]) {    // picture-only button (only if BITMAPS is turned on)
    int sz = min(w, h) - 6, ox = (w - sz) / 2, oy = (h - sz) / 2;
    for (int yy = 0; yy < sz; yy++) {
      const uint16_t* srow = bmps[i] + (yy * BMP / sz) * BMP;
      for (int xx = 0; xx < sz; xx++) tile.drawPixel(ox + xx, oy + yy, srow[xx * BMP / sz]);
    }
  }
  if (k.text.length()) {
    tile.setTextColor(c565(k.fg));
    tile.setTextDatum(middle_center);
    const lgfx::IFont* fonts[4] = { &fonts::FreeSansBold18pt7b, &fonts::FreeSansBold12pt7b, &fonts::FreeSansBold9pt7b, &fonts::Font2 };
    String lines[6]; int n = 0, lh = 0;
    for (int f = 0; f < 4; f++) {
      tile.setFont(fonts[f]);
      lh = tile.fontHeight() + 2;
      n = wrapLines(k.text, w - 8, lines, 6);
      bool fits = n * lh <= h - 6;
      for (int j = 0; j < n && fits; j++) if (tile.textWidth(lines[j]) > w - 6) fits = false;
      if (fits) break;
    }
    int y0 = h / 2 - (n - 1) * lh / 2;
    for (int j = 0; j < n; j++) tile.drawString(lines[j], w / 2, y0 + j * lh);
  }
  // one write pass into the framebuffer, swapping bytes from SRAM
  uint16_t* src = (uint16_t*)tile.getBuffer();
  uint16_t* fb  = (uint16_t*)lcd._bus_instance.getFrameBuffer(0);
  for (int yy = 0; yy < h; yy++) {
    int sy = y + yy; if (sy < 0 || sy >= 480) continue;
    uint16_t* s = src + yy * CELL_W;
    uint16_t* d = fb + sy * 800;
    for (int xx = 0; xx < w; xx++) {
      int sx = x + xx; if (sx < 0 || sx >= 800) continue;
      uint16_t v = s[xx]; d[sx] = (v >> 8) | (v << 8);
    }
  }
  flushRect(x, y, w, h);
}

void drawAll() {
  lcd.fillScreen(TFT_BLACK);
  fixBytes(0, 0, 800, 480);
  present();
  for (int i = 0; i < NKEYS; i++) keys[i].dirty = true;
}

void message(const String& title, const String& body, uint16_t color = TFT_WHITE) {
  lcd.fillScreen(TFT_BLACK);
  int lines = 1; for (unsigned j = 0; j < body.length(); j++) if (body[j] == '|') lines++;
  bool logo = lines <= 3;                                   // room for the shield above the text
  int ty = 150, by = 220;
  if (logo) {
    drawLogo(lcd, PB_LOGO_220, PB_LOGO_220_W, PB_LOGO_220_H, 400 - PB_LOGO_220_W / 2, 18, 0x000000, 0xFFFFFF);
    ty = 285; by = 340;
  }
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(color);
  lcd.setFont(&fonts::FreeSansBold18pt7b);
  lcd.drawString(title, 400, ty);
  lcd.setFont(&fonts::FreeSans12pt7b);
  lcd.setTextColor(TFT_WHITE);
  int y = by, start = 0;
  while (true) {
    int bar = body.indexOf('|', start);
    lcd.drawString(bar < 0 ? body.substring(start) : body.substring(start, bar), 400, y);
    y += 38;
    if (bar < 0) break;
    start = bar + 1;
  }
  fixBytes(0, 0, 800, 480);
  present();
}

void configModeCallback(WiFiManager*) {
  message("Wi-Fi setup", "On your phone, join the Wi-Fi network:|PB-Deck-Setup|"
          "Then pick your network and enter its password.", lcd.color565(0, 200, 255));
}

// ---------- protocol ----------
String param(const String& line, const char* name) {
  String key = String(" ") + name + "=";
  int p = line.indexOf(key);
  if (p < 0) return "";
  p += key.length();
  if (p < (int)line.length() && line[p] == '"') {
    int e = p + 1;
    while (e < (int)line.length() && !(line[e] == '"' && line[e - 1] != '\\')) e++;
    return line.substring(p + 1, e);
  }
  int e = line.indexOf(' ', p);
  return e < 0 ? line.substring(p) : line.substring(p, e);
}

uint32_t parseColor(const String& s) {
  if (s.startsWith("#")) return strtoul(s.c_str() + 1, nullptr, 16);
  if (s.startsWith("rgb(")) {
    int r, g, b; if (sscanf(s.c_str(), "rgb(%d,%d,%d)", &r, &g, &b) == 3) return (r << 16) | (g << 8) | b;
  }
  return 0;
}

String b64decode(const String& s) {
  if (!s.length()) return "";
  size_t outLen = 0;
  std::unique_ptr<unsigned char[]> buf(new unsigned char[s.length()]);
  if (mbedtls_base64_decode(buf.get(), s.length(), &outLen, (const unsigned char*)s.c_str(), s.length()) != 0) return "";
  return String((const char*)buf.get(), outLen);
}

int keyIndex(const String& k) {
  int slash = k.indexOf('/');
  if (slash >= 0) return k.substring(0, slash).toInt() * COLS + k.substring(slash + 1).toInt();
  return k.toInt();
}

void send(const String& s) { if (client.connected()) { client.print(s); client.print("\n"); } }

void handleLine(const String& line) {
  lastRx = millis();
  if (line.startsWith("PING")) { send("PONG" + line.substring(4)); return; }
  if (line.startsWith("PONG")) return;
  if (line.startsWith("BEGIN")) {
    Serial.println(line);
    send("ADD-DEVICE DEVICEID=" + deviceId + " PRODUCT_NAME=\"" + PRODUCT_NAME +
         "\" KEYS_TOTAL=32 KEYS_PER_ROW=8 BITMAPS=0 COLORS=hex TEXT=true TEXT_STYLE=false BRIGHTNESS=false");
    return;
  }
  if (line.startsWith("ADD-DEVICE")) {
    Serial.println(line);
    if (line.indexOf("OK") > 0) { for (int i = 0; i < NKEYS; i++) keys[i] = Key(); drawAll(); }
    else message("Companion refused the deck", line, TFT_RED);
    return;
  }
  if (line.startsWith("KEY-STATE")) {
    int i = keyIndex(param(line, "KEY"));
    if (i < 0 || i >= NKEYS) return;
    Key& k = keys[i];
    String c = param(line, "COLOR"); if (c.length()) k.bg = parseColor(c);
    String tc = param(line, "TEXTCOLOR"); if (tc.length()) k.fg = parseColor(tc);
    if (line.indexOf(" TEXT=") >= 0) {
      k.text = b64decode(param(line, "TEXT"));
      k.text.replace("\\n", "\n");          // Companion stores typed "\n" literally
    }
    int bp = line.indexOf(" BITMAP=");
    if (bp >= 0) {
      if (!bmps[i]) bmps[i] = (uint16_t*)ps_malloc(BMP * BMP * 2);
      static uint8_t* rgb = nullptr;
      if (!rgb) rgb = (uint8_t*)ps_malloc(BMP * BMP * 3 + 8);
      String b = param(line, "BITMAP");
      size_t n = 0;
      if (bmps[i] && rgb && mbedtls_base64_decode(rgb, BMP * BMP * 3 + 8, &n, (const unsigned char*)b.c_str(), b.length()) == 0 && n >= (size_t)BMP * BMP * 3) {
        for (int p = 0; p < BMP * BMP; p++) bmps[i][p] = lcd.color565(rgb[p * 3], rgb[p * 3 + 1], rgb[p * 3 + 2]);
        k.hasBmp = true;
      }
    }
    String type = param(line, "TYPE");
    if (type == "PAGEUP")   { k.text = "Page\nUp";   k.bg = 0x2C3E50; k.fg = 0xFFFFFF; }
    if (type == "PAGEDOWN") { k.text = "Page\nDown"; k.bg = 0x2C3E50; k.fg = 0xFFFFFF; }
    if (type == "PAGENUM")  { k.text = "Page";       k.bg = 0x2C3E50; k.fg = 0xFFFFFF; }
    String pr = param(line, "PRESSED"); if (pr.length()) k.pressed = (pr == "1" || pr == "true");
    k.dirty = true;
    return;
  }
  if (line.startsWith("KEYS-CLEAR")) { for (int i = 0; i < NKEYS; i++) { keys[i] = Key(); } return; }
}

void connectCompanion() {
  lastConnTry = millis();
  Serial.printf("Connecting to Companion %s:%d...\n", COMPANION_IP, COMPANION_PORT);
  if (client.connect(COMPANION_IP, COMPANION_PORT, 3000)) {
    client.setNoDelay(true);
    connected = true;
    lastRx = lastPing = millis();
    Serial.println("Connected");
  } else {
    connected = false;
    message("PB Deck", String("Waiting for Companion at ") + COMPANION_IP + "|Retrying...", TFT_ORANGE);
  }
}

// ---------- setup / loop ----------
String rx;
void setup() {
  rx.reserve(40000);
  Serial.begin(115200);
  delay(300);
  Wire.begin(19, 20);
  Out.reset(); Out.setMode(IO_OUTPUT);
  Out.setState(IO0, IO_LOW); Out.setState(IO1, IO_LOW); delay(20);
  Out.setState(IO0, IO_HIGH); delay(100); Out.setMode(IO1, IO_INPUT);
  if (!lcd.begin()) { Serial.println("lcd.begin failed"); return; }
  pinMode(TFT_BL, OUTPUT); digitalWrite(TFT_BL, HIGH);
  ts.begin(); ts.setRotation(ROTATION_NORMAL);

  message("PB Deck", "Connecting to Wi-Fi...");
  delay(1500);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("pb-deck");
  WiFiManager wm;
  wm.setAPCallback(configModeCallback);
  wm.setConfigPortalTimeout(300);
  if (!wm.autoConnect("PB-Deck-Setup")) { message("Wi-Fi not set up", "Restarting...", TFT_RED); delay(3000); ESP.restart(); }
  // Keep Wi-Fi modem power-save ON: with it off the radio competes with the RGB panel for PSRAM and the screen flickers
  WiFi.setSleep(true);
  WiFi.setAutoReconnect(true);
  uint8_t mac[6]; WiFi.macAddress(mac);
  char id[24]; snprintf(id, sizeof(id), "pbdeck-%02x%02x%02x", mac[3], mac[4], mac[5]);
  deviceId = id;
  Serial.printf("Wi-Fi %s IP %s id %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), id);
  connectCompanion();
}


void loop() {
  // ---- network ----
  if (!client.connected()) {
    if (connected) { connected = false; message("PB Deck", "Lost Companion - reconnecting...", TFT_ORANGE); }
    if (millis() - lastConnTry > 3000) connectCompanion();
  } else {
    while (client.available()) {
      char ch = client.read();
      if (ch == '\n') { rx.trim(); if (rx.length()) handleLine(rx); rx = ""; }
      else if (rx.length() < 40000) rx += ch;
    }
    if (millis() - lastPing > 2000) { send("PING pbdeck"); lastPing = millis(); }
    if (millis() - lastRx > 10000) { Serial.println("Companion silent - reconnecting"); client.stop(); }
  }

  // ---- touch ----
  ts.read();
  int now = -1;
  if (ts.isTouched) {
    int x = map(ts.points[0].x, 800, 0, 0, 799) - OFFSET_X;
    int y = map(ts.points[0].y, 480, 0, 0, 479) - OFFSET_Y;
    if (x >= 0 && y >= 0 && x < 800 && y < 480) now = (y / CELL_H) * COLS + (x / CELL_W);
  }
  if (now != touchKey) {
    int prev = touchKey;
    touchKey = now;
    if (prev >= 0) { send("KEY-PRESS DEVICEID=" + deviceId + " KEY=" + prev + " PRESSED=false"); keys[prev].dirty = true; }
    if (now >= 0)  { send("KEY-PRESS DEVICEID=" + deviceId + " KEY=" + now + " PRESSED=true");  keys[now].dirty = true; touchStart = millis(); }
  }
  // hold the bottom-right button 10 s to forget Wi-Fi
  if (touchKey == NKEYS - 1 && millis() - touchStart > 10000) {
    message("Forgetting Wi-Fi", "Restarting into setup mode...", TFT_ORANGE);
    WiFiManager wm; wm.resetSettings(); delay(2000); ESP.restart();
  }

  // ---- redraw changed keys ----
  if (connected) {
    int drawn = 0;   // pace redraws (page changes) so PSRAM traffic comes in small bursts
    for (int i = 0; i < NKEYS && drawn < 4; i++) if (keys[i].dirty) { drawKey(i); keys[i].dirty = false; drawn++; }
  }
  delay(10);
}
