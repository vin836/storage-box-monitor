# 收納箱小管家

用 ESP32-CAM 從上方拍攝收納箱，發現某一格的耗材用完，就傳 Discord 通知提醒補貨。

**即時畫面：https://vin836.github.io/storage-box-monitor/**

![網頁畫面](preview.png)

（圖中的畫面和資料是模擬的）

## 運作方式

1. 每格底部貼鮮豔色紙，ESP32-CAM 每 5 秒檢查一次。
2. 看到的色紙超過 60%，就判斷這格是空的。
3. 連續 3 次都是空的，才傳 Discord 通知並附上照片。
4. 補貨後再用完，才會重新通知。

## 材料

- ESP32-CAM（AI Thinker，OV2640 鏡頭）
- USB 燒錄底板，或另一塊 ESP32 開發板當 USB 轉接器
- 收納箱、鮮豔色紙、鏡頭支架
- 2.4GHz Wi-Fi

## 安裝

1. 在 Arduino IDE 安裝 esp32（by Espressif Systems），並在程式庫管理員安裝 PubSubClient（by Nick O'Leary）。
2. 把 `secrets.example.h` 複製成 `secrets.h`，填入 Wi-Fi、Webhook 和 PIN。
3. 開發板選 AI Thinker ESP32-CAM。
4. IO0 接 GND，按 RST，然後上傳。
5. 拔掉 IO0 的線，再按 RST。

## 使用

1. 連同一個 Wi-Fi，打開 Discord 收到的網址。
2. 按「管理」並輸入 PIN，在畫面上拖曳框出每一格。
3. 清空格子，按「全部校正空箱」，再把東西放回去。

## 限制

- 只能判斷「空了」，不能判斷「快用完」。
- 鏡頭或箱子移動後，要重新框選和校正。
- 管理功能只能在同一個 Wi-Fi 內使用，即時畫面則可以在任何地方看。

## 網路直播

CAM 把照片傳到公開的 MQTT 轉送站（broker.hivemq.com），再由 `docs/index.html` 顯示，有人看時大約每 2 秒更新一次。

- 轉送站沒有密碼，任何人都可能看到畫面，也可能傳入假畫面，所以只適合展示。鏡頭不要拍到人。
- 不想公開時，在管理頁按「關閉網路直播」。
- 自己架設時，請把 `LIVE_TOPIC` 和 `docs/index.html` 的 `TOPIC` 改成另一組相同的名稱。

## 資料夾

- `box_monitor_v3`：最新版，有網路直播
- `box_monitor_v2`：沒有網路直播的版本
- `docs`：即時畫面網頁，使用 [MQTT.js](https://github.com/mqttjs/MQTT.js)（MIT 授權）
