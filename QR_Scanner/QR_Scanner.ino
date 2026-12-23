/*
  QR_Scanner - XIAO ESP32S3 Sense
  ---------------------------------------------------------------
  Reads QR codes with the camera, decodes them ON the ESP32
  (quirc library, files included in this folder), and shows the
  result on a web page together with the live camera view.

  Arduino IDE -> Tools:
    Board            : XIAO_ESP32S3
    PSRAM            : OPI PSRAM          (required)
    Partition Scheme : Maximum APP (7.9MB APP No OTA/No FS)  or Huge APP
    USB CDC On Boot  : Enabled
    Upload Speed     : 115200

  After upload: open Serial Monitor (115200), press RESET, and open
  the printed http://<ip> address in a browser on the same WiFi.
*/

#include "esp_camera.h"
#include <WiFi.h>
#include "esp_http_server.h"
#include "img_converters.h"
#include "quirc.h"
#include "esp_heap_caps.h"

// ===========================
// WiFi credentials
// ===========================
const char* ssid     = "YOUR_WIFI_NAME";      // your 2.4 GHz Wi-Fi name
const char* password = "YOUR_WIFI_PASSWORD";  // your Wi-Fi password

// ===========================
// XIAO ESP32S3 Sense camera pins
// ===========================
#define PWDN_GPIO_NUM   -1
#define RESET_GPIO_NUM  -1
#define XCLK_GPIO_NUM   10
#define SIOD_GPIO_NUM   40
#define SIOC_GPIO_NUM   39
#define Y9_GPIO_NUM     48
#define Y8_GPIO_NUM     11
#define Y7_GPIO_NUM     12
#define Y6_GPIO_NUM     14
#define Y5_GPIO_NUM     16
#define Y4_GPIO_NUM     18
#define Y3_GPIO_NUM     17
#define Y2_GPIO_NUM     15
#define VSYNC_GPIO_NUM  38
#define HREF_GPIO_NUM   47
#define PCLK_GPIO_NUM   13

// ===========================
// Settings
// ===========================
#define JPEG_QUALITY        40     // web preview quality (0-100); lower = faster
#define PREVIEW_INTERVAL_MS 80     // preview video capped at ~12 fps so QR decoding gets priority
#define HISTORY_SIZE        10     // how many recent scans to keep
#define REPEAT_GAP_MS       3000   // same code again is logged only after this gap
#define MAX_TEXT_LEN        1024   // longest text shown on the page
#define LED_PIN             21     // onboard orange LED (active LOW)
#define DETECT_HOLD_MS      400    // how long "detected" stays on after the code leaves view
#define FRAME_W             320
#define FRAME_H             240

// ---------- shared state ----------
static SemaphoreHandle_t jpgMutex;
static uint8_t*  latestJpg      = nullptr;
static size_t    latestJpgLen   = 0;
static uint32_t  frameCounter   = 0;

static SemaphoreHandle_t qrMutex;
struct ScanEntry { String text; uint32_t ms; };
static ScanEntry history[HISTORY_SIZE];
static int       historyCount   = 0;     // entries currently stored
static uint32_t  scanId         = 0;     // increases on each new logged scan
static String    lastText       = "";
static uint32_t  lastSeenMs     = 0;
static uint32_t  lastFoundMs    = 0;     // for the "QR found!" status
static float     currentFps     = 0;

// detection (QR seen, decoded or not)
static uint32_t  lastDetectMs   = 0;
static int       cornersX[4]    = {0, 0, 0, 0};
static int       cornersY[4]    = {0, 0, 0, 0};
static bool      cornersDecoded = false;  // was the outlined code also read?

static struct quirc*      qr = nullptr;
static struct quirc_code  qrCode;        // large structs: kept global, not on stack
static struct quirc_data  qrData;

static httpd_handle_t webServer    = nullptr;
static httpd_handle_t streamServer = nullptr;

// ===================================================================
// Helpers
// ===================================================================
static String payloadToString(const uint8_t* p, int len) {
  if (len > MAX_TEXT_LEN) len = MAX_TEXT_LEN;
  String s;
  s.reserve(len);
  for (int i = 0; i < len; i++) s += (char)p[i];
  return s;
}

static String jsonEscape(const String& in) {
  String out;
  out.reserve(in.length() + 16);
  for (size_t i = 0; i < in.length(); i++) {
    uint8_t c = (uint8_t)in[i];
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += (char)c;   // UTF-8 bytes pass through unchanged
        }
    }
  }
  return out;
}

static void recordScan(const String& text) {
  uint32_t now = millis();
  xSemaphoreTake(qrMutex, portMAX_DELAY);
  lastFoundMs = now;
  bool repeat = (text == lastText) && (now - lastSeenMs < REPEAT_GAP_MS);
  lastSeenMs = now;
  if (!repeat) {
    lastText = text;
    // shift history down, newest at index 0
    for (int i = HISTORY_SIZE - 1; i > 0; i--) history[i] = history[i - 1];
    history[0].text = text;
    history[0].ms   = now;
    if (historyCount < HISTORY_SIZE) historyCount++;
    scanId++;
    Serial.printf("[QR] %s\n", text.c_str());
  }
  xSemaphoreGive(qrMutex);
}

// ===================================================================
// Pipeline (runs in parallel on both cores):
//   cameraTask  (core 1): grab frame -> copy to fast RAM -> decode QR
//   previewTask (core 0): grayscale -> JPEG for the web view (rate-capped)
// ===================================================================
static uint8_t*       previewGray      = nullptr;   // frame copy for the preview encoder
static volatile bool  previewBusy      = false;
static TaskHandle_t   previewTaskHandle = nullptr;
static float          decodeMsAvg      = 0;          // average QR processing time per frame
static float          videoFps         = 0;

static void previewTask(void*) {
  uint32_t fpsTimer = millis();
  int frames = 0;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);          // wait for a new frame copy

    uint8_t* jpg = nullptr;
    size_t jpgLen = 0;
    bool ok = fmt2jpg(previewGray, FRAME_W * FRAME_H, FRAME_W, FRAME_H,
                      PIXFORMAT_GRAYSCALE, JPEG_QUALITY, &jpg, &jpgLen);
    previewBusy = false;

    if (ok) {
      xSemaphoreTake(jpgMutex, portMAX_DELAY);
      if (latestJpg) free(latestJpg);
      latestJpg = jpg;
      latestJpgLen = jpgLen;
      frameCounter++;
      xSemaphoreGive(jpgMutex);
      frames++;
    }

    uint32_t now = millis();
    if (now - fpsTimer >= 1000) {
      videoFps = frames * 1000.0f / (now - fpsTimer);
      frames = 0;
      fpsTimer = now;
    }
  }
}

static void cameraTask(void*) {
  uint32_t fpsTimer = millis();
  uint32_t lastPreviewMs = 0;
  uint32_t lastStatsMs = millis();
  int fpsFrames = 0;

  for (;;) {
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }

    int w, h;
    uint8_t* img = quirc_begin(qr, &w, &h);
    bool sizeOk = (w == (int)fb->width && h == (int)fb->height);
    if (sizeOk) memcpy(img, fb->buf, w * h);          // into fast internal RAM

    // hand a copy to the preview encoder if it is free and the rate cap allows
    uint32_t nowMs = millis();
    if (sizeOk && !previewBusy && nowMs - lastPreviewMs >= PREVIEW_INTERVAL_MS) {
      memcpy(previewGray, fb->buf, w * h);
      previewBusy = true;
      lastPreviewMs = nowMs;
      xTaskNotifyGive(previewTaskHandle);
    }
    esp_camera_fb_return(fb);                         // camera can capture the next frame now

    if (!sizeOk) { quirc_end(qr); continue; }

    // ---- QR detect + decode ----
    uint32_t t0 = micros();
    quirc_end(qr);

    int count = quirc_count(qr);
    for (int i = 0; i < count; i++) {
      quirc_extract(qr, i, &qrCode);
      quirc_decode_error_t err = quirc_decode(&qrCode, &qrData);
      if (err == QUIRC_ERROR_DATA_ECC) {              // maybe seen mirrored
        quirc_flip(&qrCode);
        err = quirc_decode(&qrCode, &qrData);
      }
      bool decoded = (err == QUIRC_SUCCESS);

      // remember the outline of the first code in the frame
      if (i == 0) {
        xSemaphoreTake(qrMutex, portMAX_DELAY);
        lastDetectMs = millis();
        for (int k = 0; k < 4; k++) {
          cornersX[k] = qrCode.corners[k].x;
          cornersY[k] = qrCode.corners[k].y;
        }
        cornersDecoded = decoded;
        xSemaphoreGive(qrMutex);
      }

      if (decoded) {
        recordScan(payloadToString(qrData.payload, qrData.payload_len));
      }
    }
    float ms = (micros() - t0) / 1000.0f;
    decodeMsAvg = decodeMsAvg ? decodeMsAvg * 0.9f + ms * 0.1f : ms;

    // onboard LED on while a QR code is in view
    bool inView = lastDetectMs && (millis() - lastDetectMs < DETECT_HOLD_MS);
    digitalWrite(LED_PIN, inView ? LOW : HIGH);

    // ---- stats ----
    fpsFrames++;
    uint32_t now = millis();
    if (now - fpsTimer >= 1000) {
      currentFps = fpsFrames * 1000.0f / (now - fpsTimer);
      fpsFrames = 0;
      fpsTimer = now;
    }
    if (now - lastStatsMs >= 5000) {
      lastStatsMs = now;
      Serial.printf("[stats] scan %.1f fps | video %.1f fps | decode %.1f ms | free internal RAM %u KB\n",
                    currentFps, videoFps, decodeMsAvg,
                    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    }
    taskYIELD();
  }
}

// ===================================================================
// Web page
// ===================================================================
static const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>XIAO QR Scanner</title>
<style>
  :root { --bg:#0f1115; --card:#181b22; --line:#2a2f3a; --text:#e8eaed; --dim:#9aa0a6; --ok:#34c759; --acc:#4da3ff; }
  * { box-sizing:border-box; }
  body { margin:0; font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif; background:var(--bg); color:var(--text); }
  .wrap { max-width:980px; margin:0 auto; padding:16px; display:grid; gap:16px; grid-template-columns:1fr; }
  @media (min-width:860px) { .wrap { grid-template-columns: 1.1fr 1fr; } }
  h1 { font-size:18px; margin:0; grid-column:1/-1; display:flex; justify-content:space-between; align-items:center; }
  .card { background:var(--card); border:1px solid var(--line); border-radius:12px; padding:14px; }
  .cam { position:relative; }
  .cam img { width:100%; border-radius:8px; display:block; background:#000; aspect-ratio:4/3; }
  .cam.found img { outline:3px solid var(--ok); }
  .view { position:relative; }
  .view canvas { position:absolute; inset:0; width:100%; height:100%; pointer-events:none; }
  .badge { position:absolute; top:10px; left:10px; padding:6px 12px; border-radius:999px; font-size:13px; font-weight:600;
           background:rgba(0,0,0,.6); color:#ddd; border:1px solid rgba(255,255,255,.25); transition:background .15s; }
  .badge.det { background:rgba(255,196,0,.92); color:#1a1400; border-color:transparent; }
  .badge.ok  { background:rgba(52,199,89,.95); color:#06210f; border-color:transparent; }
  .status { font-size:13px; color:var(--dim); }
  .status b { color:var(--text); }
  .dot { display:inline-block; width:8px; height:8px; border-radius:50%; background:var(--dim); margin-right:6px; }
  .found .dot, .dot.on { background:var(--ok); }
  .label { font-size:12px; text-transform:uppercase; letter-spacing:.06em; color:var(--dim); margin-bottom:6px; }
  #latest { font-size:20px; line-height:1.35; word-break:break-word; white-space:pre-wrap; min-height:56px;
            padding:12px; background:#0c0e12; border:1px solid var(--line); border-radius:8px; }
  #latest a { color:var(--acc); }
  #latest.empty { color:var(--dim); font-size:15px; }
  .row { display:flex; gap:8px; margin-top:10px; align-items:center; }
  button { background:#262b36; color:var(--text); border:1px solid var(--line); border-radius:8px; padding:8px 12px; cursor:pointer; font-size:14px; }
  button:hover { background:#2f3542; }
  #copyMsg { font-size:13px; color:var(--ok); }
  ul { list-style:none; margin:0; padding:0; }
  li { padding:8px 0; border-top:1px solid var(--line); font-size:14px; word-break:break-word; }
  li:first-child { border-top:none; }
  li .t { color:var(--dim); font-size:12px; margin-right:8px; }
  .hint { font-size:12px; color:var(--dim); margin-top:8px; }
</style>
</head>
<body>
<div class="wrap">
  <h1>XIAO ESP32S3 QR Scanner <span class="status" id="fps"></span></h1>

  <div class="card cam" id="camCard">
    <div class="view">
      <img id="stream" alt="camera">
      <canvas id="overlay"></canvas>
      <div class="badge" id="badge">⚪ No QR</div>
    </div>
    <div class="row status"><span class="dot" id="dot"></span><span id="status">Connecting…</span></div>
    <div class="hint">Hold the QR code 10–25 cm from the camera, in good light, filling about a third of the view.</div>
  </div>

  <div style="display:grid; gap:16px; align-content:start;">
    <div class="card">
      <div class="label">Latest scan</div>
      <div id="latest" class="empty">No QR code read yet</div>
      <div class="row">
        <button id="copyBtn" disabled>Copy</button>
        <button id="clearBtn">Clear history</button>
        <span id="copyMsg"></span>
      </div>
    </div>
    <div class="card">
      <div class="label">History</div>
      <ul id="hist"><li class="status">Nothing yet</li></ul>
    </div>
  </div>
</div>

<script>
const streamUrl = 'http://' + location.hostname + ':81/stream';
const img = document.getElementById('stream');
img.src = streamUrl;
img.onerror = () => setTimeout(() => { img.src = streamUrl + '?t=' + Date.now(); }, 1000);

let lastId = -1, latestText = '', clearedBefore = 0;

function isUrl(s) { return /^https?:\/\/\S+$/i.test(s.trim()); }
function ago(ms) {
  const s = Math.round(ms / 1000);
  if (s < 60) return s + 's ago';
  const m = Math.round(s / 60);
  return m < 60 ? m + 'm ago' : Math.round(m / 60) + 'h ago';
}
function setLatest(text) {
  const box = document.getElementById('latest');
  box.textContent = '';
  box.classList.remove('empty');
  if (isUrl(text)) {
    const a = document.createElement('a');
    a.href = text.trim(); a.target = '_blank'; a.rel = 'noopener'; a.textContent = text;
    box.appendChild(a);
  } else {
    box.textContent = text;
  }
  latestText = text;
  document.getElementById('copyBtn').disabled = false;
}
function renderHistory(list, now) {
  const ul = document.getElementById('hist');
  ul.textContent = '';
  const shown = list.filter(e => e.id > clearedBefore);
  if (!shown.length) { const li = document.createElement('li'); li.className='status'; li.textContent='Nothing yet'; ul.appendChild(li); return; }
  for (const e of shown) {
    const li = document.createElement('li');
    const t = document.createElement('span'); t.className = 't'; t.textContent = ago(now - e.ms);
    li.appendChild(t);
    li.appendChild(document.createTextNode(e.text));
    ul.appendChild(li);
  }
}

function drawOverlay(d) {
  const cv = document.getElementById('overlay');
  const dpr = window.devicePixelRatio || 1;
  const w = cv.clientWidth, h = cv.clientHeight;
  if (cv.width !== Math.round(w * dpr) || cv.height !== Math.round(h * dpr)) {
    cv.width = Math.round(w * dpr); cv.height = Math.round(h * dpr);
  }
  const ctx = cv.getContext('2d');
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);

  const badge = document.getElementById('badge');
  if (!d.detected || d.corners.length !== 4) {
    badge.className = 'badge'; badge.textContent = '⚪ No QR';
    return;
  }
  const color = d.decoded ? '#34c759' : '#ffc400';
  badge.className = 'badge ' + (d.decoded ? 'ok' : 'det');
  badge.textContent = d.decoded ? '🟢 QR read ✓' : '🟡 QR detected – hold steady';

  const sx = w / d.fw, sy = h / d.fh;
  ctx.strokeStyle = color; ctx.fillStyle = color; ctx.lineWidth = 3; ctx.lineJoin = 'round';
  ctx.beginPath();
  d.corners.forEach(([x, y], i) => i ? ctx.lineTo(x * sx, y * sy) : ctx.moveTo(x * sx, y * sy));
  ctx.closePath(); ctx.stroke();
  for (const [x, y] of d.corners) { ctx.beginPath(); ctx.arc(x * sx, y * sy, 4, 0, Math.PI * 2); ctx.fill(); }
}

async function poll() {
  try {
    const r = await fetch('/qr', { cache: 'no-store' });
    const d = await r.json();
    drawOverlay(d);
    const found = d.found_recently;
    document.getElementById('camCard').classList.toggle('found', found);
    document.getElementById('status').innerHTML = found ? '<b>QR found!</b>' : 'Scanning…';
    document.getElementById('fps').textContent =
      'scan ' + d.fps.toFixed(1) + ' fps · video ' + d.vfps.toFixed(1) + ' fps · decode ' + d.dms + ' ms';
    if (d.id !== lastId) {
      lastId = d.id;
      if (d.history.length && d.history[0].id > clearedBefore) setLatest(d.history[0].text);
    }
    renderHistory(d.history, d.now);
  } catch (e) {
    document.getElementById('status').textContent = 'Connection lost – retrying…';
  }
  setTimeout(poll, 200);
}
poll();

document.getElementById('copyBtn').onclick = async () => {
  const msg = document.getElementById('copyMsg');
  try {
    if (navigator.clipboard && window.isSecureContext) {
      await navigator.clipboard.writeText(latestText);
    } else {                       // plain http page: use the old method
      const ta = document.createElement('textarea');
      ta.value = latestText; document.body.appendChild(ta); ta.select();
      document.execCommand('copy'); ta.remove();
    }
    msg.textContent = 'Copied';
  } catch (e) { msg.textContent = 'Copy failed'; }
  setTimeout(() => msg.textContent = '', 1500);
};
document.getElementById('clearBtn').onclick = () => {
  clearedBefore = lastId;
  document.getElementById('latest').textContent = 'No QR code read yet';
  document.getElementById('latest').classList.add('empty');
  document.getElementById('copyBtn').disabled = true;
  renderHistory([], 0);
};
</script>
</body>
</html>
)rawliteral";

static esp_err_t indexHandler(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, INDEX_HTML, strlen(INDEX_HTML));
}

// JSON with the scan history: { id, now, fps, found_recently, history:[{id,ms,text}] }
static esp_err_t qrHandler(httpd_req_t* req) {
  String json;
  json.reserve(2048);
  xSemaphoreTake(qrMutex, portMAX_DELAY);
  uint32_t now = millis();
  json += "{\"id\":";            json += scanId;
  json += ",\"now\":";           json += now;
  json += ",\"fps\":";           json += String(currentFps, 1);
  json += ",\"vfps\":";          json += String(videoFps, 1);
  json += ",\"dms\":";           json += String(decodeMsAvg, 0);
  json += ",\"found_recently\":"; json += (lastFoundMs && now - lastFoundMs < 1000) ? "true" : "false";
  bool detected = lastDetectMs && (now - lastDetectMs < DETECT_HOLD_MS);
  json += ",\"detected\":";      json += detected ? "true" : "false";
  json += ",\"decoded\":";       json += (detected && cornersDecoded) ? "true" : "false";
  json += ",\"fw\":";            json += FRAME_W;
  json += ",\"fh\":";            json += FRAME_H;
  json += ",\"corners\":[";
  if (detected) {
    for (int k = 0; k < 4; k++) {
      if (k) json += ",";
      json += "["; json += cornersX[k]; json += ","; json += cornersY[k]; json += "]";
    }
  }
  json += "]";
  json += ",\"history\":[";
  for (int i = 0; i < historyCount; i++) {
    if (i) json += ",";
    json += "{\"id\":";   json += (scanId - i);
    json += ",\"ms\":";   json += history[i].ms;
    json += ",\"text\":\""; json += jsonEscape(history[i].text); json += "\"}";
  }
  json += "]}";
  xSemaphoreGive(qrMutex);

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, json.c_str(), json.length());
}

// MJPEG stream of the latest preview frame
#define PART_BOUNDARY "123456789000000000000987654321"
static const char* STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char* STREAM_BOUNDARY     = "\r\n--" PART_BOUNDARY "\r\n";
static const char* STREAM_PART         = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

static esp_err_t streamHandler(httpd_req_t* req) {
  esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  if (res != ESP_OK) return res;
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  uint8_t* buf = nullptr;
  size_t   bufCap = 0;
  uint32_t lastFrame = 0;
  char     partHdr[64];

  while (true) {
    // wait for a new frame
    size_t len = 0;
    xSemaphoreTake(jpgMutex, portMAX_DELAY);
    if (latestJpg && frameCounter != lastFrame) {
      if (latestJpgLen > bufCap) {
        uint8_t* nb = (uint8_t*)ps_realloc(buf, latestJpgLen);
        if (nb) { buf = nb; bufCap = latestJpgLen; }
      }
      if (latestJpgLen <= bufCap) {
        memcpy(buf, latestJpg, latestJpgLen);
        len = latestJpgLen;
        lastFrame = frameCounter;
      }
    }
    xSemaphoreGive(jpgMutex);

    if (!len) { vTaskDelay(pdMS_TO_TICKS(15)); continue; }

    size_t hlen = snprintf(partHdr, sizeof(partHdr), STREAM_PART, (unsigned)len);
    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, partHdr, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char*)buf, len);
    if (res != ESP_OK) break;     // browser closed the stream
  }
  free(buf);
  return res;
}

static void startServers() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.ctrl_port   = 32768;
  if (httpd_start(&webServer, &config) == ESP_OK) {
    httpd_uri_t indexUri = { "/",   HTTP_GET, indexHandler, nullptr };
    httpd_uri_t qrUri    = { "/qr", HTTP_GET, qrHandler,    nullptr };
    httpd_register_uri_handler(webServer, &indexUri);
    httpd_register_uri_handler(webServer, &qrUri);
  }

  config.server_port = 81;
  config.ctrl_port   = 32769;
  if (httpd_start(&streamServer, &config) == ESP_OK) {
    httpd_uri_t streamUri = { "/stream", HTTP_GET, streamHandler, nullptr };
    httpd_register_uri_handler(streamServer, &streamUri);
  }
}

// ===================================================================
// Setup / loop
// ===================================================================
void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("\nQR Scanner starting...");

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);   // LED off

  if (!psramFound()) {
    Serial.println("PSRAM not found! Set Tools -> PSRAM -> OPI PSRAM and re-upload.");
    while (true) delay(1000);
  }

  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk  = XCLK_GPIO_NUM;
  config.pin_pclk  = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href  = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn  = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_GRAYSCALE;   // QR decoding needs grayscale
  config.frame_size   = FRAMESIZE_QVGA;        // 320x240: good speed/accuracy balance
  config.fb_location  = CAMERA_FB_IN_PSRAM;
  config.fb_count     = 2;
  config.grab_mode    = CAMERA_GRAB_LATEST;
  config.jpeg_quality = 12;

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x  (check the camera board is clicked in)\n", err);
    while (true) delay(1000);
  }

  sensor_t* s = esp_camera_sensor_get();
  if (s) {
    if (s->id.PID == OV3660_PID) s->set_vflip(s, 1);
    s->set_contrast(s, 1);       // a bit more contrast helps decoding
  }

  // QR decoder
  qr = quirc_new();
  if (!qr || quirc_resize(qr, FRAME_W, FRAME_H) < 0) {
    Serial.println("quirc: not enough memory");
    while (true) delay(1000);
  }

  jpgMutex = xSemaphoreCreateMutex();
  qrMutex  = xSemaphoreCreateMutex();

  // WiFi
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  WiFi.setSleep(false);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi connected");

  startServers();

    previewGray = (uint8_t*)ps_malloc(FRAME_W * FRAME_H);
  if (!previewGray) {
    Serial.println("Not enough PSRAM for preview buffer");
    while (true) delay(1000);
  }
  // preview JPEG encoding on core 0 (next to WiFi), QR decoding on core 1
  xTaskCreatePinnedToCore(previewTask, "previewTask", 12288, nullptr, 2, &previewTaskHandle, 0);
  xTaskCreatePinnedToCore(cameraTask,  "cameraTask",  32768, nullptr, 5, nullptr, 1);

  Serial.print("QR Scanner ready! Open http://");
  Serial.println(WiFi.localIP());
}

void loop() {
  delay(10000);
}
