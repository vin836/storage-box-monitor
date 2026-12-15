// 收納箱補貨偵測 - ESP32-CAM (AI Thinker) 單板版
// 原理：每格底部貼鮮豔色紙。看得到大部分色紙 = 空了 -> 傳 Discord 通知。
// 網頁：開機後 Discord 會收到網址，連同一個 Wi-Fi 的人都能打開看。
//       按「管理」輸入 PIN 後，才能新增格子、校正和改設定。設定斷電不會消失。

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Preferences.h>
#include <ESPmDNS.h>
#include <PubSubClient.h>  // 程式庫管理員搜尋 PubSubClient (Nick O'Leary)
#include <time.h>
#include "esp_camera.h"

#include "secrets.h"  // Wi-Fi、Webhook、PIN，請從 secrets.example.h 複製

// ====== 可調整的參數 ======
const bool SEND_PHOTO = true;                  // 通知時附上照片
const int COLOR_TOLERANCE = 30;                // 顏色容許誤差，越大越寬鬆
const int CONFIRM_TIMES = 3;                   // 連續幾次結果相同才算數
const unsigned long CHECK_INTERVAL_MS = 5000;  // 每幾毫秒檢查一次

// 網路直播：傳到公開的 MQTT 轉送站，任何有網址的人都看得到。
// LIVE_TOPIC 要和 docs/index.html 裡的 TOPIC 一樣。
const char* MQTT_HOST = "broker.hivemq.com";
const int MQTT_PORT = 1883;
const char* LIVE_TOPIC = "boxmon-h93f6sq0oemy";
const unsigned long LIVE_INTERVAL_MS = 2000;   // 有人看時每幾毫秒傳一張
const unsigned long WATCH_TIMEOUT_MS = 30000;  // 多久沒有觀眾就停止傳送

const int MAX_BOXES = 9;

struct Box {
  int16_t x, y, w, h;
  uint8_t r, g, b;   // 校正後的色紙顏色 (三色比例，總和約 255)
  uint8_t calibrated;
};

Box boxes[MAX_BOXES];
int boxCount = 0;

char names[MAX_BOXES][32];
int emptyPercent = 60;  // 看到超過這個比例的色紙就算空，可在網頁調整
bool paused = false;

// 以下是執行中的狀態，不會存檔
enum { BOX_UNKNOWN, BOX_FULL, BOX_EMPTY };
int percentNow[MAX_BOXES];
int emptyStreak[MAX_BOXES];
int fullStreak[MAX_BOXES];
int boxState[MAX_BOXES];
bool pending[MAX_BOXES];  // 空了但還沒成功通知

struct LogItem {
  uint32_t t;
  bool empty;
  char name[32];
};
const int MAX_LOG = 20;
LogItem logs[MAX_LOG];  // 最新的放最前面
int logCount = 0;

uint8_t* jpgBuf = nullptr;  // 最近一張照片，多人同時看時共用
size_t jpgLen = 0;
unsigned long jpgTime = 0;

Preferences prefs;
WebServer server(80);
unsigned long lastCheck = 0;
unsigned long lastWifiTry = 0;
bool announced = false;

WiFiClient mqttNet;
PubSubClient mqtt(mqttNet);
bool liveOn = true;  // 可在網頁「管理」關閉
bool hasViewer = false;
unsigned long lastWatch = 0;
unsigned long lastLive = 0;
unsigned long lastMqttTry = 0;

// ---------- 儲存設定 ----------
void saveBoxes() {
  prefs.putInt("count", boxCount);
  prefs.putBytes("boxes", boxes, sizeof(boxes));
  prefs.putBytes("names", names, sizeof(names));
}

void setName(int i, const String& name) {
  strncpy(names[i], name.c_str(), sizeof(names[i]) - 1);
  names[i][sizeof(names[i]) - 1] = 0;
}

void loadBoxes() {
  emptyPercent = constrain(prefs.getInt("th", 60), 20, 95);
  paused = prefs.getInt("paused", 0) == 1;
  liveOn = prefs.getInt("live", 1) == 1;
  if (prefs.getBytesLength("boxes") != sizeof(boxes)) return;
  prefs.getBytes("boxes", boxes, sizeof(boxes));
  boxCount = constrain(prefs.getInt("count", 0), 0, MAX_BOXES);
  if (prefs.getBytesLength("names") == sizeof(names)) {
    prefs.getBytes("names", names, sizeof(names));
  }
  for (int i = 0; i < boxCount; i++) {
    names[i][sizeof(names[i]) - 1] = 0;
    if (!names[i][0]) setName(i, "第 " + String(i + 1) + " 格");
  }
}

void resetState(int i) {
  percentNow[i] = 0;
  emptyStreak[i] = 0;
  fullStreak[i] = 0;
  boxState[i] = BOX_UNKNOWN;
  pending[i] = false;
}

void addLog(int i, bool empty) {
  for (int k = MAX_LOG - 1; k > 0; k--) logs[k] = logs[k - 1];
  time_t now = time(nullptr);
  logs[0].t = now > 1700000000 ? (uint32_t)now : 0;  // 還沒對時就記 0
  logs[0].empty = empty;
  memcpy(logs[0].name, names[i], sizeof(names[i]));
  if (logCount < MAX_LOG) logCount++;
}

// ---------- 相機 ----------
bool initCamera() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = 5;   c.pin_d1 = 18;  c.pin_d2 = 19;  c.pin_d3 = 21;
  c.pin_d4 = 36;  c.pin_d5 = 39;  c.pin_d6 = 34;  c.pin_d7 = 35;
  c.pin_xclk = 0;
  c.pin_pclk = 22;
  c.pin_vsync = 25;
  c.pin_href = 23;
  c.pin_sccb_sda = 26;
  c.pin_sccb_scl = 27;
  c.pin_pwdn = 32;
  c.pin_reset = -1;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_RGB565;
  c.frame_size = FRAMESIZE_QVGA;  // 320 x 240
  c.fb_count = 1;
  c.fb_location = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  c.grab_mode = CAMERA_GRAB_WHEN_EMPTY;

  esp_err_t err = esp_camera_init(&c);
  if (err != ESP_OK) {
    Serial.printf("相機啟動失敗: 0x%x (檢查排線與 5V 供電)\n", err);
    return false;
  }
  // 關掉自動白平衡，避免東西一換顏色就跟著飄
  sensor_t* s = esp_camera_sensor_get();
  s->set_whitebal(s, 0);
  return true;
}

camera_fb_t* takePhoto() {
  // 緩衝區裡是舊畫面，先丟掉一張
  camera_fb_t* fb = esp_camera_fb_get();
  if (fb) esp_camera_fb_return(fb);
  return esp_camera_fb_get();
}

bool refreshJpg() {
  if (jpgBuf && millis() - jpgTime < 1000) return true;
  camera_fb_t* fb = takePhoto();
  if (!fb) return false;
  uint8_t* buf = nullptr;
  size_t len = 0;
  bool ok = frame2jpg(fb, 80, &buf, &len);
  esp_camera_fb_return(fb);
  if (!ok) {
    free(buf);
    return false;
  }
  free(jpgBuf);
  jpgBuf = buf;
  jpgLen = len;
  jpgTime = millis();
  return true;
}

// 讀一個像素，換算成「三色比例」，這樣亮度改變時影響較小。太暗回傳 false
bool readColor(camera_fb_t* fb, int x, int y, int& r, int& g, int& b) {
  int i = (y * fb->width + x) * 2;
  uint16_t p = (fb->buf[i] << 8) | fb->buf[i + 1];
  int R = ((p >> 11) & 0x1F) << 3;
  int G = ((p >> 5) & 0x3F) << 2;
  int B = (p & 0x1F) << 3;
  int sum = R + G + B;
  if (sum < 60) return false;
  r = R * 255 / sum;
  g = G * 255 / sum;
  b = B * 255 / sum;
  return true;
}

int measurePercent(camera_fb_t* fb, const Box& box) {
  int total = 0, match = 0;
  for (int y = box.y; y < box.y + box.h; y += 2) {
    for (int x = box.x; x < box.x + box.w; x += 2) {
      total++;
      int r, g, b;
      if (!readColor(fb, x, y, r, g, b)) continue;
      int diff = abs(r - box.r) + abs(g - box.g) + abs(b - box.b);
      if (diff <= COLOR_TOLERANCE) match++;
    }
  }
  return total ? match * 100 / total : 0;
}

bool calibrateBox(camera_fb_t* fb, Box& box) {
  long sr = 0, sg = 0, sb = 0, n = 0;
  // 只取中間一半，避開格子邊緣
  for (int y = box.y + box.h / 4; y < box.y + box.h * 3 / 4; y++) {
    for (int x = box.x + box.w / 4; x < box.x + box.w * 3 / 4; x++) {
      int r, g, b;
      if (!readColor(fb, x, y, r, g, b)) continue;
      sr += r; sg += g; sb += b; n++;
    }
  }
  if (n < 20) return false;  // 太暗
  box.r = sr / n; box.g = sg / n; box.b = sb / n;
  box.calibrated = 1;
  return true;
}

// ---------- 網路 ----------
bool connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  Serial.print("連線 Wi-Fi");
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(500);
    Serial.print(".");
  }
  bool ok = WiFi.status() == WL_CONNECTED;
  Serial.println(ok ? " 成功" : " 失敗");
  if (ok) {
    Serial.println("網頁: http://" + WiFi.localIP().toString());
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    MDNS.end();
    MDNS.begin("boxmonitor");  // 部分裝置可用 http://boxmonitor.local
  }
  return ok;
}

String jsonText(const String& s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') out += '\\';
    if ((uint8_t)c >= 32) out += c;
  }
  return out;
}

bool sendDiscord(const String& text, bool photo) {
  if (WiFi.status() != WL_CONNECTED) return false;
  WiFiClientSecure client;
  client.setInsecure();  // 不驗證憑證：專題展示用，正式產品應加上 CA 憑證
  HTTPClient http;
  if (!http.begin(client, WEBHOOK_URL)) return false;
  String json = "{\"content\":\"" + jsonText(text) + "\",\"allowed_mentions\":{\"parse\":[]}}";

  int code = 0;
  uint8_t* body = nullptr;
  if (photo && refreshJpg()) {
    String head = "--boxmon\r\nContent-Disposition: form-data; name=\"payload_json\"\r\n"
                  "Content-Type: application/json\r\n\r\n" + json +
                  "\r\n--boxmon\r\nContent-Disposition: form-data; name=\"files[0]\"; filename=\"box.jpg\"\r\n"
                  "Content-Type: image/jpeg\r\n\r\n";
    String tail = "\r\n--boxmon--\r\n";
    size_t total = head.length() + jpgLen + tail.length();
    body = (uint8_t*)(psramFound() ? ps_malloc(total) : malloc(total));
    if (body) {
      memcpy(body, head.c_str(), head.length());
      memcpy(body + head.length(), jpgBuf, jpgLen);
      memcpy(body + head.length() + jpgLen, tail.c_str(), tail.length());
      http.addHeader("Content-Type", "multipart/form-data; boundary=boxmon");
      code = http.POST(body, total);
      free(body);
    }
  }
  if (!body) {  // 不附照片，或照片準備失敗
    http.addHeader("Content-Type", "application/json");
    code = http.POST(json);
  }
  Serial.printf("Discord 回應: %d\n", code);  // 200 或 204 = 成功
  http.end();
  return code == 200 || code == 204;
}

// ---------- 設定網頁 ----------
const char PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="zh-Hant"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>收納箱小管家</title><style>
:root{--bg:#eef1ee;--card:#fff;--ink:#1d2b26;--sub:#5d6d66;--line:#d5ddd8;--main:#17644c;--on:#fff;--bad:#b3361f;--badbg:#fbe6e0;--ok:#17644c;--okbg:#dff0e8}
@media(prefers-color-scheme:dark){:root{--bg:#121917;--card:#1c2623;--ink:#e8efec;--sub:#9db0a8;--line:#31403b;--main:#6fd0ac;--on:#0d1f18;--bad:#ff9a84;--badbg:#43231c;--ok:#7fdcb8;--okbg:#173a2e}}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--ink);font:16px/1.5 system-ui,"Noto Sans TC","Microsoft JhengHei",sans-serif}
main{max-width:980px;margin:auto;padding:16px;display:grid;gap:16px}
header{display:flex;align-items:center;justify-content:space-between;gap:12px}
h1{font-size:22px;margin:0}h2{font-size:17px;margin:0 0 10px}
#net{font-size:14px;color:var(--sub)}
#sum{font-size:26px;font-weight:700;padding:16px;border-radius:14px;background:var(--okbg);color:var(--ok)}
#sum.bad{background:var(--badbg);color:var(--bad)}
section{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:14px;min-width:0}
canvas{width:100%;display:block;border-radius:8px;background:#222}
canvas.edit{touch-action:none;cursor:crosshair;outline:3px solid var(--main)}
.cols{display:grid;gap:16px}@media(min-width:760px){.cols{grid-template-columns:3fr 2fr;align-items:start}}
.box{padding:12px 0;border-top:1px solid var(--line)}.box:first-child{border:0;padding-top:0}
.row{display:flex;justify-content:space-between;align-items:center;gap:8px}
.name{font-weight:700;overflow-wrap:anywhere}
.tag{font-size:14px;padding:2px 10px;border-radius:99px;white-space:nowrap;background:var(--okbg);color:var(--ok)}
.tag.bad{background:var(--badbg);color:var(--bad)}.tag.off{background:var(--bg);color:var(--sub)}
.sub{font-size:14px;color:var(--sub)}
button{font:inherit;min-height:44px;padding:8px 14px;border-radius:10px;border:1px solid var(--line);background:var(--card);color:var(--ink);cursor:pointer}
button.main{background:var(--main);color:var(--on);border-color:var(--main)}button.red{color:var(--bad)}
button:focus-visible{outline:3px solid var(--main);outline-offset:2px}
.btns{display:flex;flex-wrap:wrap;gap:8px;margin-top:10px}
input[type=range]{width:100%;accent-color:var(--main)}
#log{list-style:none;margin:0;padding:0}#log li{display:flex;gap:12px;padding:6px 0}#log time{color:var(--sub);white-space:nowrap}
#msg{position:fixed;left:16px;right:16px;bottom:16px;max-width:460px;margin:auto;padding:12px 16px;border-radius:10px;background:var(--ink);color:var(--bg)}
[hidden]{display:none!important}
</style></head><body><main>
<header><div><h1>收納箱小管家</h1><div id="net">連線中…</div></div><button id="adm">管理</button></header>
<div id="sum">讀取中…</div>
<div class="cols">
<section><h2>即時畫面</h2><canvas id="c" width="320" height="240"></canvas>
<p class="sub" id="tip" hidden>在畫面上拖曳，就能新增一格。框選色紙裡面，不要框到邊緣。</p></section>
<section><h2>每格狀態</h2><div id="list"></div></section></div>
<section id="panel" hidden><h2>管理</h2>
<label for="th">看到多少色紙算空：<b id="thv"></b></label>
<input type="range" id="th" min="20" max="95" step="5">
<div class="btns"><button class="main" id="cal">全部校正空箱</button><button id="pause"></button><button id="live"></button><button id="test">傳測試通知</button><button class="red" id="clr">刪除所有格子</button></div></section>
<section><h2>最近紀錄</h2><ul id="log"></ul></section>
</main><div id="msg" role="status" hidden></div>
<script>
const $=id=>document.getElementById(id),c=$('c'),g=c.getContext('2d');
let img=null,S={boxes:[],events:[]},drag=null,pin='',tm;
function el(t,cls,txt){const e=document.createElement(t);if(cls)e.className=cls;if(txt!=null)e.textContent=txt;return e;}
function say(t){$('msg').textContent=t;$('msg').hidden=false;clearTimeout(tm);tm=setTimeout(()=>$('msg').hidden=true,4000);}
async function post(u,d={}){try{const r=await fetch(u,{method:'POST',body:new URLSearchParams({...d,pin})});say(await r.text());await status();return r.ok;}catch(e){say('連線失敗，請再試一次');return false;}}
function draw(){if(img)g.drawImage(img,0,0,320,240);g.lineWidth=2;g.font='bold 14px sans-serif';
 S.boxes.forEach((b,i)=>{const k=b.s==2?'#ff5a3c':b.cal?'#3ddc97':'#ffd23f';g.strokeStyle=k;g.strokeRect(b.x,b.y,b.w,b.h);
  g.fillStyle=k;g.fillRect(b.x,b.y,20,18);g.fillStyle='#111';g.fillText(i+1,b.x+6,b.y+14);});
 if(drag){g.strokeStyle='#fff';g.strokeRect(drag.x,drag.y,drag.a-drag.x,drag.b-drag.y);}}
function label(b){return !b.cal?['尚未校正','off']:b.s==2?['空了','bad']:b.s==1?['有東西','']:['確認中','off'];}
function btn(t,f,cls){const b=el('button',cls,t);b.onclick=f;return b;}
function list(){const L=$('list');L.replaceChildren();
 if(!S.boxes.length)L.append(el('p','sub','還沒有格子。按「管理」後在畫面上拖曳新增。'));
 S.boxes.forEach((b,i)=>{const d=el('div','box'),r=el('div','row'),[t,k]=label(b);
  r.append(el('span','name',(i+1)+'. '+b.name),el('span','tag '+k,t));d.append(r);
  if(b.cal)d.append(el('div','sub','看到色紙 '+b.p+'%'));
  if(pin){const n=el('div','btns');n.append(btn('改名',()=>{const v=prompt('這格放什麼？（最多 10 個字）',b.name);if(v)post('/rename',{i,name:v});}),
   btn('校正',()=>{if(confirm('這一格已經清空了嗎？'))post('/calibrate',{i});}),
   btn('刪除',()=>{if(confirm('刪除「'+b.name+'」？'))post('/delete',{i});},'red'));d.append(n);}
  L.append(d);});}
let lastKey='';
function render(){const e=S.boxes.filter(b=>b.cal&&b.s==2);
 $('sum').className=e.length?'bad':'';
 $('sum').textContent=!S.boxes.some(b=>b.cal)?'還沒設定好格子':e.length?'需要補貨：'+e.map(b=>b.name).join('、'):'目前不用補貨';
 $('net').textContent='已連線'+(S.paused?'，通知暫停中':'');
 const key=JSON.stringify([S.boxes,pin]);if(key!=lastKey){lastKey=key;list();}
 const G=$('log');G.replaceChildren();
 if(!S.events.length)G.append(el('li','sub','還沒有紀錄'));
 S.events.forEach(v=>{const l=el('li');l.append(el('time','',v.t?new Date(v.t*1000).toLocaleString('zh-TW',{month:'numeric',day:'numeric',hour:'2-digit',minute:'2-digit',hour12:false}):'時間未知'),el('span','',v.name+(v.e?' 空了':' 已補貨')));G.append(l);});
 if(document.activeElement!=$('th')){$('th').value=S.th;$('thv').textContent=S.th+'%';}
 $('pause').textContent=S.paused?'恢復通知':'暫停通知';$('live').textContent=S.live?'關閉網路直播':'開啟網路直播';draw();}
async function status(){S=await(await fetch('/status')).json();render();}
function pos(e){const r=c.getBoundingClientRect(),q=(v,m)=>Math.max(0,Math.min(m,Math.round(v)));return[q((e.clientX-r.left)*320/r.width,320),q((e.clientY-r.top)*240/r.height,240)];}
c.onpointerdown=e=>{if(!pin)return;const[x,y]=pos(e);drag={x,y,a:x,b:y};c.setPointerCapture(e.pointerId);};
c.onpointermove=e=>{if(drag){[drag.a,drag.b]=pos(e);draw();}};
c.onpointercancel=()=>{drag=null;draw();};
c.onpointerup=()=>{if(!drag)return;const d=drag;drag=null;const w=Math.abs(d.a-d.x),h=Math.abs(d.b-d.y);draw();
 if(w<10||h<10)return;const name=prompt('這格放什麼？（最多 10 個字）','第 '+(S.boxes.length+1)+' 格');
 if(name)post('/add',{x:Math.min(d.x,d.a),y:Math.min(d.y,d.b),w,h,name});};
function mode(){const on=!!pin;$('panel').hidden=$('tip').hidden=!on;c.className=on?'edit':'';$('adm').textContent=on?'離開管理':'管理';render();}
$('adm').onclick=async()=>{if(pin){pin='';return mode();}const v=prompt('輸入管理 PIN');if(!v)return;pin=v;if(!await post('/login'))pin='';mode();};
$('cal').onclick=()=>{if(confirm('所有格子都清空了嗎？'))post('/calibrate');};
$('clr').onclick=()=>{if(confirm('確定刪除所有格子？'))post('/clear');};
$('pause').onclick=()=>post('/settings',{paused:S.paused?0:1});
$('live').onclick=()=>post('/settings',{live:S.live?0:1});
$('test').onclick=()=>post('/test');
$('th').oninput=()=>$('thv').textContent=$('th').value+'%';
$('th').onchange=async()=>{await post('/settings',{th:$('th').value});$('th').blur();};
async function loop(){if(!document.hidden)try{const r=await fetch('/photo?t='+Date.now());if(r.ok)img=await createImageBitmap(await r.blob());await status();}catch(e){$('net').textContent='連不到裝置，重試中…';}
 setTimeout(loop,2000);}
loop();
</script></body></html>
)HTML";

void reply(int code, const char* text) {
  server.send(code, "text/plain; charset=utf-8", text);
}

// 會改設定的功能都要先通過 PIN
bool allowed() {
  if (server.arg("pin") == ADMIN_PIN) return true;
  reply(403, "PIN 不正確");
  return false;
}

int boxIndex() {  // 沒有指定或超出範圍時回傳 -1
  if (!server.hasArg("i")) return -1;
  int i = server.arg("i").toInt();
  return i >= 0 && i < boxCount ? i : -1;
}

bool validName(const String& name) {
  return name.length() > 0 && name.length() < sizeof(names[0]);
}

void handlePhoto() {
  if (!refreshJpg()) return reply(500, "拍照失敗");
  server.send_P(200, "image/jpeg", (const char*)jpgBuf, jpgLen);
}

String statusJson() {
  String s = "{\"th\":" + String(emptyPercent) + ",\"paused\":" + (paused ? "true" : "false") +
             ",\"live\":" + (liveOn ? "true" : "false") + ",\"boxes\":[";
  for (int i = 0; i < boxCount; i++) {
    const Box& b = boxes[i];
    if (i) s += ",";
    s += "{\"x\":" + String(b.x) + ",\"y\":" + String(b.y) +
         ",\"w\":" + String(b.w) + ",\"h\":" + String(b.h) +
         ",\"p\":" + String(percentNow[i]) + ",\"s\":" + String(boxState[i]) +
         ",\"cal\":" + (b.calibrated ? "true" : "false") +
         ",\"name\":\"" + jsonText(names[i]) + "\"}";
  }
  s += "],\"events\":[";
  for (int i = 0; i < logCount; i++) {
    if (i) s += ",";
    s += "{\"t\":" + String(logs[i].t) + ",\"e\":" + (logs[i].empty ? "true" : "false") +
         ",\"name\":\"" + jsonText(logs[i].name) + "\"}";
  }
  return s + "]}";
}

void handleStatus() {
  server.send(200, "application/json", statusJson());
}

void handleLogin() {
  if (allowed()) reply(200, "已進入管理模式");
}

void handleAdd() {
  if (!allowed()) return;
  if (boxCount >= MAX_BOXES) return reply(400, "最多 9 格");
  String name = server.arg("name");
  if (!validName(name)) return reply(400, "名稱太長或空白，最多 10 個字");
  int x = constrain((int)server.arg("x").toInt(), 0, 309);
  int y = constrain((int)server.arg("y").toInt(), 0, 229);
  int w = constrain((int)server.arg("w").toInt(), 10, 320 - x);
  int h = constrain((int)server.arg("h").toInt(), 10, 240 - y);
  boxes[boxCount] = {(int16_t)x, (int16_t)y, (int16_t)w, (int16_t)h, 0, 0, 0, 0};
  setName(boxCount, name);
  resetState(boxCount);
  boxCount++;
  saveBoxes();
  reply(200, "已新增，清空這格後按校正");
}

void handleRename() {
  if (!allowed()) return;
  int i = boxIndex();
  String name = server.arg("name");
  if (i < 0) return reply(400, "找不到這一格");
  if (!validName(name)) return reply(400, "名稱太長或空白，最多 10 個字");
  setName(i, name);
  saveBoxes();
  reply(200, "已改名");
}

void handleDelete() {
  if (!allowed()) return;
  int i = boxIndex();
  if (i < 0) return reply(400, "找不到這一格");
  for (int k = i; k < boxCount - 1; k++) {
    boxes[k] = boxes[k + 1];
    memcpy(names[k], names[k + 1], sizeof(names[k]));
    percentNow[k] = percentNow[k + 1];
    emptyStreak[k] = emptyStreak[k + 1];
    fullStreak[k] = fullStreak[k + 1];
    boxState[k] = boxState[k + 1];
    pending[k] = pending[k + 1];
  }
  boxCount--;
  saveBoxes();
  reply(200, "已刪除");
}

void handleClear() {
  if (!allowed()) return;
  boxCount = 0;
  saveBoxes();
  reply(200, "已刪除所有格子");
}

void handleCalibrate() {
  if (!allowed()) return;
  if (boxCount == 0) return reply(400, "請先新增格子");
  int only = boxIndex();
  if (server.hasArg("i") && only < 0) return reply(400, "找不到這一格");
  camera_fb_t* fb = takePhoto();
  if (!fb) return reply(500, "拍照失敗");
  bool ok = true;
  for (int i = 0; i < boxCount; i++) {
    if (only >= 0 && i != only) continue;
    if (!calibrateBox(fb, boxes[i])) {
      ok = false;
      continue;
    }
    resetState(i);
    percentNow[i] = measurePercent(fb, boxes[i]);
    boxState[i] = BOX_EMPTY;  // 剛校正時本來就是空的，所以不通知
  }
  esp_camera_fb_return(fb);
  saveBoxes();
  reply(ok ? 200 : 500, ok ? "校正完成，把東西放回去吧" : "有格子太暗，請加燈後再校正");
}

void handleSettings() {
  if (!allowed()) return;
  if (server.hasArg("th")) {
    emptyPercent = constrain((int)server.arg("th").toInt(), 20, 95);
    prefs.putInt("th", emptyPercent);
  }
  if (server.hasArg("paused")) {
    paused = server.arg("paused") == "1";
    prefs.putInt("paused", paused ? 1 : 0);
  }
  if (server.hasArg("live")) {
    liveOn = server.arg("live") == "1";
    prefs.putInt("live", liveOn ? 1 : 0);
    if (!liveOn) {
      hasViewer = false;
      mqtt.disconnect();
    }
  }
  reply(200, "已儲存");
}

void handleTest() {
  if (!allowed()) return;
  bool ok = sendDiscord("這是測試通知", SEND_PHOTO);
  reply(ok ? 200 : 500, ok ? "已傳送，請看 Discord" : "傳送失敗，請檢查網路和 Webhook");
}

// ---------- 偵測 ----------
void checkBoxes() {
  camera_fb_t* fb = takePhoto();
  if (!fb) {
    Serial.println("拍照失敗");
    return;
  }
  for (int i = 0; i < boxCount; i++) {
    if (boxes[i].calibrated) percentNow[i] = measurePercent(fb, boxes[i]);
  }
  esp_camera_fb_return(fb);

  for (int i = 0; i < boxCount; i++) {
    if (!boxes[i].calibrated) continue;
    if (percentNow[i] >= emptyPercent) {
      emptyStreak[i]++;
      fullStreak[i] = 0;
    } else {
      fullStreak[i]++;
      emptyStreak[i] = 0;
    }
    Serial.printf("第 %d 格: 色紙 %d%%\n", i + 1, percentNow[i]);

    if (fullStreak[i] >= CONFIRM_TIMES && boxState[i] != BOX_FULL) {
      if (boxState[i] == BOX_EMPTY) addLog(i, false);  // 已補貨
      boxState[i] = BOX_FULL;
      pending[i] = false;
    }
    if (emptyStreak[i] >= CONFIRM_TIMES && boxState[i] != BOX_EMPTY) {
      boxState[i] = BOX_EMPTY;
      pending[i] = true;
      addLog(i, true);
    }
    // 傳送失敗或暫停中會保留，之後再傳
    if (pending[i] && !paused && sendDiscord("「" + String(names[i]) + "」用完了，請補貨！", SEND_PHOTO)) {
      pending[i] = false;
    }
  }
}

// ---------- 網路直播 ----------
void onMqtt(char* topic, uint8_t* payload, unsigned int length) {
  // 只訂閱 /watch，收到就代表有人正在看
  hasViewer = true;
  lastWatch = millis();
}

bool publishLive(const char* name, const uint8_t* data, size_t len) {
  String topic = String(LIVE_TOPIC) + "/" + name;
  if (!mqtt.beginPublish(topic.c_str(), len, false)) return false;  // false = 轉送站不保留
  for (size_t i = 0; i < len; i += 1024) {
    size_t n = len - i < 1024 ? len - i : 1024;
    if (mqtt.write(data + i, n) != n) {
      mqtt.disconnect();  // 傳到一半失敗，重新連線比較安全
      return false;
    }
  }
  return mqtt.endPublish();
}

void handleLive() {
  if (!liveOn || WiFi.status() != WL_CONNECTED) return;
  if (!mqtt.connected()) {
    if (lastMqttTry && millis() - lastMqttTry < 15000) return;
    String id = "boxmon-" + WiFi.macAddress();
    bool ok = mqtt.connect(id.c_str());
    lastMqttTry = millis();
    Serial.println(ok ? "直播轉送站: 已連線" : "直播轉送站: 連線失敗，稍後重試");
    if (!ok) return;
    mqtt.subscribe((String(LIVE_TOPIC) + "/watch").c_str());
  }
  mqtt.loop();
  if (hasViewer && millis() - lastWatch > WATCH_TIMEOUT_MS) hasViewer = false;
  if (!hasViewer || millis() - lastLive < LIVE_INTERVAL_MS) return;
  lastLive = millis();
  String status = statusJson();
  if (!publishLive("status", (const uint8_t*)status.c_str(), status.length())) return;
  if (refreshJpg()) publishLive("photo", jpgBuf, jpgLen);
}

void setup() {
  Serial.begin(115200);
  delay(500);
  prefs.begin("boxmon", false);
  loadBoxes();
  connectWiFi();  // 先連 Wi-Fi 再開相機，減少相機干擾連線

  if (!initCamera()) {
    sendDiscord("相機啟動失敗，請檢查排線與電源", false);
    delay(10000);
    ESP.restart();
  }

  server.on("/", []() { server.send_P(200, "text/html; charset=utf-8", PAGE); });
  server.on("/photo", HTTP_GET, handlePhoto);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/login", HTTP_POST, handleLogin);
  server.on("/add", HTTP_POST, handleAdd);
  server.on("/rename", HTTP_POST, handleRename);
  server.on("/delete", HTTP_POST, handleDelete);
  server.on("/clear", HTTP_POST, handleClear);
  server.on("/calibrate", HTTP_POST, handleCalibrate);
  server.on("/settings", HTTP_POST, handleSettings);
  server.on("/test", HTTP_POST, handleTest);
  server.begin();
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMqtt);
  mqtt.setSocketTimeout(5);
  lastWifiTry = millis();
}

void loop() {
  server.handleClient();
  handleLive();

  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiTry >= 20000) {  // 斷線時自動重連
      connectWiFi();
      lastWifiTry = millis();
    }
  } else if (!announced) {
    announced = true;
    sendDiscord("收納箱小管家已上線，連同一個 Wi-Fi 後打開：http://" + WiFi.localIP().toString(), false);
  }

  if (millis() - lastCheck >= CHECK_INTERVAL_MS) {
    lastCheck = millis();
    checkBoxes();
  }
}
