# ESP32-OTA

ESP32向けのOTA（Over-The-Air）ファームウェア更新が可能なWebサーバーアプリケーション。

## 機能

- **WiFi接続管理**
  - DHCP / 静的IP設定に対応
  - storageパーティションへの設定保存
  - 接続エラー時の自動APモード

- **OTAファームウェア更新**
  - ArduinoOTAによるWiFi経由の更新
  - パスワード認証付きHTTP POSTによるファームウェア更新
  - OTA用app領域、設定保存用storage、Web UI配信用SPIFFSを分離

- **Syslogロギング**
  - Syslogサーバーへのログ転送
  - ファシリティ・アプリケーション名の設定

- **Webサーバー**
  - React + TypeScript製の管理画面
  - WiFi設定の変更
  - システム情報の表示
  - Syslog設定の管理

- **その他**
  - NTP同期（ntp.nict.jp）
  - WiFi設定リセット（GPIO 18）

## ハードウェア要件

- ESP32開発ボード
- GPIO 18: WiFi設定リセット用ボタン

## 依存関係

### PlatformIOライブラリ

platformio.iniを参照してください。

### フロントエンド

- React 19
- TypeScript
- Vite
- TailwindCSS

## セットアップ

### 1. ファームウェアのビルドとアップロード

```bash
# プロジェクトディレクトリへ移動
cd ESP32-OTA

# OTA認証パスワードを設定
export ESP32_OTA_PASSWORD='your-strong-password'

# ビルドとアップロード
pio run --target upload

# シリアルモニターでログを確認
pio device monitor
```

### 2. WiFi設定

初回起動時、`wifi.json` が存在しない場合、APモードで起動します。

- SSID: `ESP32-OTA`
- パスワード: なし
- IPアドレス: `192.168.0.1`

ブラウザで `http://192.168.0.1` にアクセスし、WiFi設定を行います。

### 3. フロントエンドの開発

```bash
cd frontend

# 依存関係のインストール
npm ci --legacy-peer-deps

# 開発サーバーの開始
npm run dev

# プロダクションビルド
npm run build
```

### 4. Web UI用SPIFFSデータのアップロード

```bash
# frontend/dist を data/web へコピーしてgzip化し、Web UI配信用SPIFFSへアップロード
make prepare_web
pio run --target uploadfs
```

`uploadfs` はWeb UI配信用の `spiffs` パーティションだけを更新します。`/wifi.json`、`/syslog.json`、`/ntp.json` は設定保存用の `storage` パーティションに保存されるため、Web UI更新では消えません。

### 5. 初期設定ファイルをstorageへ投入する場合

初期ファイルを配置したい場合は、`storage_data/` に `/wifi.json` や `/syslog.json` として置き、USB接続した状態で専用ターゲットを実行します。`uploadstorage` は `storage` パーティション全体を上書きするため、初回投入や明示的に初期化したい場合だけ使用してください。

```bash
pio run --target buildstorage
pio run --target uploadstorage --upload-port /dev/ttyUSB0
```

## 設定ファイル

### wifi.json

設定保存用 `storage` パーティションのルートディレクトリに配置するWiFi設定ファイルです。
ゲートウェイ設定も必要です（`nameservers`と`gateway`は別フィールド）。

```json
{
  "ssid": "your_wifi_ssid",
  "password": "your_wifi_password",
  "hostname": "ESP32-OTA",
  "type": "dhcp",
  "ipaddress": "",
  "gateway": "",
  "netmask": "",
  "nameservers": []
}
```

静的IP設定の場合（`type: "static"`）:

```json
{
  "ssid": "your_wifi_ssid",
  "password": "your_wifi_password",
  "hostname": "ESP32-OTA",
  "type": "static",
  "ipaddress": "192.168.1.100",
  "gateway": "192.168.1.1",
  "netmask": "255.255.255.0",
  "nameservers": ["8.8.8.8", "8.8.4.4"]
}
```

### syslog.json

Syslogサーバーの設定ファイルです。

```json
{
  "enabled": true,
  "server": "192.168.1.10",
  "port": 514,
  "facility": "user"
}
```

## APIエンドポイント

| エンドポイント | メソッド | 説明 |
|-------------|---------|------|
| `/` | GET | 管理画面 |
| `/api/status` | GET | システム情報の取得（IP、ファームウェアバージョン、システム時間など） |
| `/api/config` | GET | 設定全体の取得（WiFi、hostname、OTA URL、Syslog、NTP） |
| `/api/config` | POST | 設定全体の更新（自動再起動） |
| `/api/wifi` | POST | WiFi設定の更新（自動再起動） |
| `/api/syslog` | POST | Syslog設定の更新 |
| `/api/ntp` | POST | NTPサーバー設定の更新 |
| `/api/ota-update` | POST | OTAファームウェア更新（OTA URLとパスワードをJSONで送信） |

## OTA更新方法

### ArduinoOTAを使用する場合

初回はUSBで通常の `esp32dev` 環境を書き込んでください。以後、ESP32がWi-Fiにつながっていれば `esp32dev_ota` 環境でOTA更新できます。`ESP32_OTA_PASSWORD` はファームウェア内のOTA認証と `espota` の `--auth` に使われるため、ビルド時とアップロード時で同じ値を設定してください。

```bash
export ESP32_OTA_PASSWORD='your-strong-password'
pio run -e esp32dev --target upload
```

```bash
export ESP32_OTA_PASSWORD='your-strong-password'
pio run -e esp32dev_ota --target upload
```

`ESP32-OTA.local` で名前解決できない環境では、IPアドレスを指定してください。

```bash
pio run -e esp32dev_ota --target upload --upload-port 192.168.x.x
```

Web UIを更新した場合はSPIFFSもOTAで更新できます。

```bash
make prepare_web
pio run -e esp32dev_ota --target uploadfs --upload-port 192.168.x.x
```

OTAホスト名は既定で `ESP32-OTA`、ポートは `3232` です。認証パスワードは固定値を持たず、`ESP32_OTA_PASSWORD` 環境変数で必ず指定します。必要なら `platformio.ini` の `build_flags` で `OTA_HOSTNAME`、`OTA_PORT` を上書きし、`upload_flags` の `--port` も同じ値に変更してください。

パーティションテーブルを変更するため、既存ファームウェアを書き込んだESP32は一度USBで `esp32dev` 環境を書き込んでください。OTAだけではパーティションテーブルは更新されません。

### HTTP POSTを使用する場合

OTA URLとパスワードを指定してファームウェアを更新します。

1. OTA URLをJSONで送信:
   ```bash
   curl -X POST -H "Content-Type: application/json" \
     -d "{\"ota_url\":\"http://your-server/firmware.bin\",\"password\":\"$ESP32_OTA_PASSWORD\"}" \
     http://esp32-ip/api/ota-update
   ```
2. 更新中は `/api/status` の `ota_pending` と `ota_in_progress` で状態を確認できます。

## WiFiのリセット

GPIO 18をGNDに接続すると、WiFi設定がリセットされ、APモードで再起動します。設定ファイルは削除されますのでご注意ください。

## ファームウェアバージョン

ビルド時に `[env:esp32dev] build_flags = -DFIRMWARE_VERSION=\"x.y.z\"` でカスタマイズ可能です。

## ライセンス

このプロジェクトはMITライセンスの下で公開されています。
