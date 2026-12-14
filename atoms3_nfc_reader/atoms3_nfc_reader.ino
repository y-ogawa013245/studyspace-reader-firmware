/**
 * StudySpace 単体ICカードリーダー ファームウェア
 * （複数環境Wi-Fi・スマホWeb設定モード・非ブロッキングLEDC音声通知 対応版）
 *
 * 対象ハードウェア構成:
 *  - マイコン本体 : M5Stack ATOMS3 Lite (ESP32-S3 / SKU: C124)
 *  - 拡張ベース   : M5Stack Atomic Port ABC Base (SKU: A130)
 *  - PORT A (I2C) : M5Stack NFC Universal Unit (ST25R3916 / SKU: U216)
 *  - PORT B (PWM) : M5Stack Unit Buzzer (パッシブブザー / SKU: U132)
 *
 * 設計上の重要ポイント:
 *  - NFC読み取り処理と音声通知処理 (BuzzerNotifier: buzzer_notifier.h) を完全に分離
 *  - ブザー駆動は LEDC PWM (Arduino-ESP32 v2.x/v3.x 両対応) による矩形波のみを使用し、直流HIGH固定を防止
 *  - ブザー再生および打刻結果LED表示は millis() ベースの非ブロッキング制御で実装
 */

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiMulti.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Update.h>
#include <esp_partition.h>
#include <esp_netif.h>

// M5Stack公式統合ライブラリ & Unit NFC (ST25R3916) ライブラリ
#define USING_UNIT_NFC
#include <M5Unified.h>
#include <M5UnitUnified.h>
#include <M5UnitUnifiedNFC.h>

#include "config.h"
#include "buzzer_notifier.h"

// NFC・ハードウェア制御インスタンス（音声通知とは分離）
m5::unit::UnitUnified Units;
m5::unit::UnitNFC nfcUnit;
m5::nfc::NFCLayerF nfcF{nfcUnit}; // FeliCa (NFC-F: Suica/PASMO/学生証等)
m5::nfc::NFCLayerA nfcA{nfcUnit}; // ISO14443A (NFC-A: MIFARE/NTAG等)

// 非ブロッキング音声通知モジュール (PORT B: Unit Buzzer U132)
BuzzerNotifier buzzer;

// ネットワーク・不揮発メモリ保存用インスタンス
WiFiMulti wifiMulti;
Preferences prefs;
WebServer webServer(80);
DNSServer dnsServer;

// ランタイム設定値（NVSまたはconfig.hからロード）
String deviceId = "";
String savedSsid = "";
String savedPass = "";
String serverBaseUrl = DEFAULT_SERVER_URL;
String terminalName = DEFAULT_TERMINAL_NAME;
bool nameNeedSync = false;
bool buzzerEnabled = DEFAULT_BUZZER_ENABLED;

// 動作モード管理
bool isSetupPortalMode = false;
bool nfcUnitAdded = false;
bool nfcInitialized = false;
bool pendingBootPing = false;

// 無線ファームウェア更新 (OTA) 状態管理（NVS保存）
String otaLatestVer = "";
String otaLatestBuilt = "";
String otaLatestUrl = "";
String otaCheckMsg = "未確認（校舎Wi-Fi接続中に自動で最新情報を確認します）";
String otaLastStatus = "";
int otaPendingAction = 0; // 0:なし, 1:再確認して設定モードへ戻る, 2:GitHubから最新を更新
bool pendingInitialOtaCheck = false;
unsigned long bootCompleteMs = 0;
unsigned long lastBgOtaCheckMs = 0;

// 連続タッチ防止用ステート
String lastIdm = "";
unsigned long lastTouchTime = 0;

// スマホ・PCリアルタイムモニター用ステート
String uiLastIdm = "";
String uiLastResult = "待機中（ICカードをかざすとここにリアルタイム表示されます）";
unsigned long uiTouchSeq = 0;
String nfcPortStatus = "未初期化";
String cachedSsidOptions = "";

// 非ブロッキングLED状態管理
unsigned long ledHoldUntilMs = 0;
bool ledHolding = false;

// ============================================================================
// 本体RGB LED (GPIO 35) 非ブロッキング制御ヘルパー
// ============================================================================
void setLedColor(uint8_t r, uint8_t g, uint8_t b) {
    neopixelWrite(RGB_LED_PIN, r, g, b);
}

void setIdleLed() {
    setLedColor(0, 4, 8);
}

/**
 * 指定時間だけLEDを指定色に保持し、時間経過後に updateLedState() で待機色へ戻す（非ブロッキング）
 */
void showTimedLed(uint8_t r, uint8_t g, uint8_t b, unsigned long durationMs) {
    setLedColor(r, g, b);
    ledHoldUntilMs = millis() + durationMs;
    ledHolding = true;
}

void updateLedState() {
    if (ledHolding && (long)(millis() - ledHoldUntilMs) >= 0) {
        ledHolding = false;
        setIdleLed();
    }
}

// 起動時・設定モード移行時のみ使用する短時間点滅
void blinkLedStartup(uint8_t r, uint8_t g, uint8_t b, int times, int durationMs) {
    for (int i = 0; i < times; i++) {
        setLedColor(r, g, b);
        delay(durationMs);
        setLedColor(0, 0, 0);
        delay(durationMs);
    }
}

// ============================================================================
// デバイスID生成（eFuse MACアドレスベース - Wi-Fi初期化前でも確実に固有MACを取得）
// ============================================================================
String buildDeviceId() {
    if (strlen(CUSTOM_DEVICE_ID) > 0) {
        return String(CUSTOM_DEVICE_ID);
    }
    uint64_t efuseMac = ESP.getEfuseMac();
    uint8_t mac[6];
    mac[0] = (efuseMac >> 0) & 0xFF;
    mac[1] = (efuseMac >> 8) & 0xFF;
    mac[2] = (efuseMac >> 16) & 0xFF;
    mac[3] = (efuseMac >> 24) & 0xFF;
    mac[4] = (efuseMac >> 32) & 0xFF;
    mac[5] = (efuseMac >> 40) & 0xFF;
    char buf[24];
    snprintf(buf, sizeof(buf), "ATOMS3_%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return String(buf);
}

// ============================================================================
// 本体メモリ（Preferences / NVS）から設定を読み込み
// ＋ setup.exe がフラッシュ書き込み時に埋め込んだプリセット領域 (0x670000: spiffs先頭4KB) の自動取り込み
// ============================================================================
void importFlashPresetIfPresent() {
    const esp_partition_t* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL);
    if (!part) return;

    char buf[512];
    memset(buf, 0, sizeof(buf));
    if (esp_partition_read(part, 0, buf, sizeof(buf) - 1) != ESP_OK) return;

    String line = String(buf);
    int nl = line.indexOf('\n');
    if (nl > 0) line = line.substring(0, nl);
    line.trim();

    if (!line.startsWith("STUDYSPACE_SET|")) return;

    int p1 = line.indexOf('|');
    int p2 = line.indexOf('|', p1 + 1);
    int p3 = line.indexOf('|', p2 + 1);
    int p4 = line.indexOf('|', p3 + 1);
    int p5 = line.indexOf('|', p4 + 1);
    if (p1 >= 0 && p2 >= 0 && p3 >= 0 && p4 >= 0 && p5 >= 0) {
        String newTermName  = line.substring(p1 + 1, p2);
        String newSsid      = line.substring(p2 + 1, p3);
        String newPass      = line.substring(p3 + 1, p4);
        String newServerUrl = line.substring(p4 + 1, p5);
        String newBuzzerStr = line.substring(p5 + 1);
        newTermName.trim();
        newSsid.trim();
        newServerUrl.trim();
        if (newServerUrl.endsWith("/")) newServerUrl.remove(newServerUrl.length() - 1);
        bool newBuzzerOn = (newBuzzerStr != "0");

        prefs.begin("studyspace", false);
        prefs.putString("term_name", newTermName);
        prefs.putString("ssid", newSsid);
        prefs.putString("pass", newPass);
        if (newServerUrl.length() > 0) prefs.putString("server_url", newServerUrl);
        prefs.putBool("buzzer_on", newBuzzerOn);
        prefs.putBool("name_sync", true);
        prefs.end();

        Serial.println("[CONFIG] Imported preset settings directly from flash (0x670000)!");
    }

    // 取り込み完了後に先頭1セクタ(4KB)を消去して次回以降の上書きを防ぐ
    esp_partition_erase_range(part, 0, 4096);
}

void loadSettingsFromNvs() {
    importFlashPresetIfPresent();

    prefs.begin("studyspace", true);
    savedSsid     = prefs.getString("ssid", "");
    savedPass     = prefs.getString("pass", "");
    serverBaseUrl = prefs.getString("server_url", DEFAULT_SERVER_URL);
    terminalName  = prefs.getString("term_name", DEFAULT_TERMINAL_NAME);
    nameNeedSync  = prefs.getBool("name_sync", false);
    buzzerEnabled = prefs.getBool("buzzer_on", DEFAULT_BUZZER_ENABLED);
    otaLatestVer     = prefs.getString("ota_latest", "");
    otaLatestBuilt   = prefs.getString("ota_built", "");
    otaLatestUrl     = prefs.getString("ota_url", "");
    otaCheckMsg      = prefs.getString("ota_chk_msg", "未確認（校舎Wi-Fi接続中に自動で最新情報を確認します）");
    otaLastStatus    = prefs.getString("ota_status", "");
    otaPendingAction = prefs.getInt("ota_action", 0);
    prefs.end();

    if (serverBaseUrl.endsWith("/")) {
        serverBaseUrl.remove(serverBaseUrl.length() - 1);
    }

    Serial.println("[CONFIG] Loaded from NVS:");
    Serial.println("  - Firmware Ver  : " + String(FIRMWARE_VERSION));
    Serial.println("  - Terminal Name : " + (terminalName.length() ? terminalName : "(未指定)"));
    Serial.println("  - Saved SSID    : " + (savedSsid.length() ? savedSsid : "(未指定)"));
    Serial.println("  - Server URL    : " + serverBaseUrl);
    Serial.println("  - Buzzer Sound  : " + String(buzzerEnabled ? "ON (有効)" : "OFF (ブザー未装着/消音)"));
    if (otaPendingAction != 0) {
        Serial.printf("  - OTA Pending   : %d\n", otaPendingAction);
    }
}

// ============================================================================
// エスケープ補助関数
// ============================================================================
String escapeHtml(const String& input) {
    String s = input;
    s.replace("&", "&amp;");
    s.replace("<", "&lt;");
    s.replace(">", "&gt;");
    s.replace("\"", "&quot;");
    return s;
}

String escapeJson(const String& input) {
    String s = input;
    s.replace("\\", "\\\\");
    s.replace("\"", "\\\"");
    return s;
}

// ============================================================================
// 無線ファームウェア更新 (GitHub Releases 経由 OTA)
// ・クロスドメイン302リダイレクトを安全に自前追従
// ・更新は裏側OTAパーティションへ書き込み、検証成功後にのみ切り替え（文鎮化防止）
// ============================================================================
String extractJsonString(const String& json, const String& key) {
    String pattern = "\"" + key + "\"";
    int keyIdx = json.indexOf(pattern);
    if (keyIdx < 0) return "";
    int colonIdx = json.indexOf(':', keyIdx + pattern.length());
    if (colonIdx < 0) return "";
    int qStart = json.indexOf('"', colonIdx + 1);
    if (qStart < 0) return "";
    String val = "";
    bool escaped = false;
    for (int i = qStart + 1; i < (int)json.length(); i++) {
        char c = json.charAt(i);
        if (escaped) {
            val += c;
            escaped = false;
        } else if (c == '\\') {
            escaped = true;
        } else if (c == '"') {
            return val;
        } else {
            val += c;
        }
    }
    return "";
}

int httpGetFollowRedirects(HTTPClient& http, WiFiClientSecure& secureClient, const String& initialUrl, int timeoutMs, bool blinkCyan, int maxRedirects = 5) {
    String currentUrl = initialUrl;
    for (int hop = 0; hop <= maxRedirects; hop++) {
        if (blinkCyan) {
            setLedColor(0, (hop % 2 == 0) ? 45 : 15, (hop % 2 == 0) ? 55 : 25);
        }
        http.end();
        secureClient.stop();
        secureClient.setInsecure();
        secureClient.setTimeout((timeoutMs + 999) / 1000);

        if (!http.begin(secureClient, currentUrl)) {
            Serial.println("[OTA] http.begin failed: " + currentUrl);
            return -1;
        }
        http.setTimeout(timeoutMs);
        http.setConnectTimeout(timeoutMs);
#ifdef HTTPC_DISABLE_REDIRECTS
        http.setFollowRedirects(HTTPC_DISABLE_REDIRECTS);
#endif
        http.addHeader("User-Agent", "StudySpace-ATOMS3/" FIRMWARE_VERSION);
        http.addHeader("Accept", "*/*");
        const char* headerKeys[] = { "Location", "location" };
        http.collectHeaders(headerKeys, 2);

        int code = http.GET();
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            String loc = http.header("Location");
            if (loc.length() == 0) loc = http.header("location");
            loc.trim();
            if (loc.length() == 0) {
                http.end();
                return code;
            }
            if (loc.startsWith("/")) {
                int schemeEnd = currentUrl.indexOf("://");
                int hostEnd = (schemeEnd >= 0) ? currentUrl.indexOf('/', schemeEnd + 3) : -1;
                String origin = (hostEnd >= 0) ? currentUrl.substring(0, hostEnd) : currentUrl;
                loc = origin + loc;
            }
            Serial.printf("[OTA] Redirect (%d) -> %s\n", code, loc.c_str());
            currentUrl = loc;
            continue;
        }
        return code;
    }
    http.end();
    return -2; // リダイレクト上限超過
}

bool checkLatestFirmwareVersion(int timeoutMs = 8000, bool blinkLed = false) {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[OTA] Wi-Fi未接続のため最新バージョン確認をスキップしました。");
        return false;
    }

    Serial.println("[OTA] GitHubから最新バージョンを確認中: " + String(OTA_VERSION_URL));
    if (blinkLed) {
        setLedColor(0, 45, 55); // 水色点灯：確認中
    }

    WiFiClientSecure secureClient;
    HTTPClient http;
    int httpCode = httpGetFollowRedirects(http, secureClient, String(OTA_VERSION_URL), timeoutMs, blinkLed);

    if (httpCode != 200) {
        String errMsg = (httpCode == 404)
            ? "⚠️ 公開中の更新情報(version.json)がまだ見つかりません"
            : ("⚠️ 最新版の確認に失敗しました (HTTP " + String(httpCode) + ")");
        Serial.println("[OTA] Check failed: " + errMsg);
        otaCheckMsg = errMsg;
        prefs.begin("studyspace", false);
        prefs.putString("ota_chk_msg", otaCheckMsg);
        prefs.end();
        http.end();
        return false;
    }

    String body = http.getString();
    http.end();

    String ver = extractJsonString(body, "version");
    String built = extractJsonString(body, "built_at");
    String url = extractJsonString(body, "url");
    ver.trim();
    built.trim();
    url.trim();

    if (ver.length() == 0) {
        otaCheckMsg = "⚠️ バージョン情報の解析に失敗しました";
        prefs.begin("studyspace", false);
        prefs.putString("ota_chk_msg", otaCheckMsg);
        prefs.end();
        return false;
    }

    otaLatestVer = ver;
    otaLatestBuilt = built;
    otaLatestUrl = (url.length() > 0) ? url : String(OTA_BINARY_URL);
    if (otaLatestVer == String(FIRMWARE_VERSION)) {
        otaCheckMsg = "✅ 確認済み：最新バージョンです";
    } else {
        otaCheckMsg = "🆕 新しいバージョンが公開されています！";
    }

    prefs.begin("studyspace", false);
    prefs.putString("ota_latest", otaLatestVer);
    prefs.putString("ota_built", otaLatestBuilt);
    prefs.putString("ota_url", otaLatestUrl);
    prefs.putString("ota_chk_msg", otaCheckMsg);
    prefs.end();

    Serial.printf("[OTA] Latest=%s (Current=%s) Built=%s\n",
                  otaLatestVer.c_str(), FIRMWARE_VERSION, otaLatestBuilt.c_str());
    return true;
}

void saveOtaStatus(const String& statusMsg) {
    otaLastStatus = statusMsg;
    prefs.begin("studyspace", false);
    prefs.putString("ota_status", otaLastStatus);
    prefs.end();
    Serial.println("[OTA] Status: " + statusMsg);
}

bool performFirmwareOtaUpdate() {
    if (WiFi.status() != WL_CONNECTED) {
        saveOtaStatus("❌ 更新失敗：校舎のWi-Fiに接続できませんでした");
        return false;
    }

    Serial.println("\n==========================================");
    Serial.println(" [OTA] 無線ファームウェア更新を開始します");
    Serial.println("==========================================");
    setLedColor(0, 45, 55);

    // 最新のメタ情報を確認（失敗しても既定の firmware_app.bin URL で続行）
    checkLatestFirmwareVersion(8000, true);
    String targetUrl = (otaLatestUrl.length() > 0) ? otaLatestUrl : String(OTA_BINARY_URL);
    String targetVer = (otaLatestVer.length() > 0) ? otaLatestVer : String("最新版");

    Serial.println("[OTA] Downloading binary: " + targetUrl);
    WiFiClientSecure secureClient;
    HTTPClient http;
    int httpCode = httpGetFollowRedirects(http, secureClient, targetUrl, 15000, true);

    if (httpCode != 200) {
        http.end();
        saveOtaStatus("❌ ダウンロード失敗 (HTTP " + String(httpCode) + ")");
        buzzer.play(SoundPattern::WARNING_ERROR);
        return false;
    }

    int contentLength = http.getSize();
    Serial.printf("[OTA] Firmware binary size: %d bytes\n", contentLength);
    if (contentLength <= 100000) {
        http.end();
        saveOtaStatus("❌ ファイルサイズが不正です (" + String(contentLength) + " bytes)");
        buzzer.play(SoundPattern::WARNING_ERROR);
        return false;
    }

    if (!Update.begin((size_t)contentLength, U_FLASH)) {
        String err = String(Update.errorString());
        http.end();
        saveOtaStatus("❌ 書き込み領域の確保に失敗: " + err);
        buzzer.play(SoundPattern::WARNING_ERROR);
        return false;
    }

    WiFiClient* stream = http.getStreamPtr();
    uint8_t buf[2048];
    size_t written = 0;
    unsigned long lastDataMs = millis();
    unsigned long lastBlinkMs = millis();
    bool ledToggle = false;
    int lastLoggedPct = -1;

    while (written < (size_t)contentLength) {
        size_t avail = stream->available();
        if (avail > 0) {
            size_t toRead = (avail > sizeof(buf)) ? sizeof(buf) : avail;
            int readLen = stream->readBytes(buf, toRead);
            if (readLen > 0) {
                size_t w = Update.write(buf, (size_t)readLen);
                if (w != (size_t)readLen) {
                    String err = String(Update.errorString());
                    Update.abort();
                    http.end();
                    saveOtaStatus("❌ フラッシュ書き込み中にエラー: " + err);
                    buzzer.play(SoundPattern::WARNING_ERROR);
                    return false;
                }
                written += w;
                lastDataMs = millis();

                int pct = (int)((written * 100ULL) / (size_t)contentLength);
                if (pct / 10 != lastLoggedPct / 10) {
                    lastLoggedPct = pct;
                    Serial.printf("[OTA] Progress: %d%% (%u / %d bytes)\n", pct, (unsigned)written, contentLength);
                }
            }
        } else {
            if (!stream->connected() && written < (size_t)contentLength) {
                break;
            }
            if (millis() - lastDataMs > 15000) {
                Update.abort();
                http.end();
                saveOtaStatus("❌ ダウンロードが途中でタイムアウトしました（元の版で起動します）");
                buzzer.play(SoundPattern::WARNING_ERROR);
                return false;
            }
            delay(5);
        }

        // 更新中ランプ：水色 ⇄ 紫 を交互に高速点滅
        if (millis() - lastBlinkMs >= 140) {
            lastBlinkMs = millis();
            ledToggle = !ledToggle;
            if (ledToggle) {
                setLedColor(0, 45, 55);
            } else {
                setLedColor(35, 0, 45);
            }
        }
        yield();
    }

    http.end();

    if (written != (size_t)contentLength) {
        Update.abort();
        saveOtaStatus("❌ 受信サイズが不足しています (" + String((unsigned)written) + "/" + String(contentLength) + ")");
        buzzer.play(SoundPattern::WARNING_ERROR);
        return false;
    }

    if (!Update.end(true)) {
        String err = String(Update.errorString());
        Update.abort();
        saveOtaStatus("❌ 更新の最終検証に失敗: " + err);
        buzzer.play(SoundPattern::WARNING_ERROR);
        return false;
    }

    Serial.println("[OTA] ✅ ファームウェア書き換え完了！新しい版で再起動します...");
    saveOtaStatus("✅ " + targetVer + " へ更新完了しました！");
    prefs.begin("studyspace", false);
    prefs.putString("ota_chk_msg", "✅ 確認済み：最新バージョンです");
    prefs.end();

    buzzer.begin(BUZZER_PIN, BUZZER_LEDC_CHANNEL, BUZZER_LEDC_RES_BIT, buzzerEnabled);
    buzzer.play(SoundPattern::ENTRY_OK);
    setLedColor(0, 60, 0);
    unsigned long waitDone = millis();
    while (millis() - waitDone < 700) {
        buzzer.update();
        delay(10);
    }
    ESP.restart();
    return true;
}

// ============================================================================
// PCからのハードウェア一括診断コマンド (STUDYSPACE_DIAG / STUDYSPACE_TEST)
// 1. ブザー (PORT B/C: GPIO 8, 7, 6, 5) の鳴動テスト
// 2. 拡張ベース PORT A & ST25R3916 (Unit NFC) のI2Cレジスタ・RF電波状態診断
// 3. 10秒間のリアルタイムNFCカード読み取りテスト (FeliCa NFC-F & ISO14443A NFC-A)
// ============================================================================
String pollNfcCardIdm();

bool initNfcUnit();

void runHardwareDiagnostics() {
    Serial.println("\n==========================================");
    Serial.println(" [DIAG] ハードウェア接続＆動作テスト開始");
    Serial.println("==========================================");

    // 0. 本体設定値の出力（即出力）
    Serial.println("DIAG_ROW|マイコン本体・設定情報|ID: " + deviceId + " / Ver: " + String(FIRMWARE_VERSION) + " / 拠点: " + (terminalName.length() ? terminalName : "(未設定)") + "|O|サーバー: " + serverBaseUrl);

    // 1. ブザー鳴動テスト (PORT B: GPIO 8 + GPIO 7) を最速実行
    Serial.println("[DIAG 1/4] Unit Buzzer (PORT B) 鳴動テスト開始...");
    buzzer.begin(BUZZER_PIN, BUZZER_LEDC_CHANNEL, BUZZER_LEDC_RES_BIT, true);
    buzzer.play(SoundPattern::ENTRY_OK);
    unsigned long bStart = millis();
    while (millis() - bStart < 380) {
        buzzer.update();
        delay(5);
    }
    buzzer.setEnabled(buzzerEnabled);
    Serial.println(String("DIAG_ROW|Unit Buzzer (PORT B 音声テスト)|PORT B (GPIO 8 / GPIO 7) / 設定: ") + (buzzerEnabled ? "ON(有効)" : "OFF(消音)") + "|O|テスト音（ピロリン♪）を再生しました（音が鳴っていれば配線正常）");

    // 2. ST25R3916 (Unit NFC) I2C レジスタ診断をWi-Fi待機より先に即実行（絶対にタイムアウトしない）
    Serial.println("[DIAG 2/4] ST25R3916 (Unit NFC) I2C レジスタ診断...");
    if (!nfcInitialized) {
        initNfcUnit();
    }
    Wire.beginTransmission(0x50);
    uint8_t i2cErr = Wire.endTransmission();
    if (i2cErr != 0) {
        nfcInitialized = false;
        initNfcUnit();
        Wire.beginTransmission(0x50);
        i2cErr = Wire.endTransmission();
    }
    uint8_t icId = 0, opCtrl = 0, modeDef = 0;
    Serial.printf("  -> I2C 0x50 ping result: %d (0 = 正常応答)\n", i2cErr);

    if (i2cErr == 0) {
        // ST25R3916 Space A レジスタ直接読み取り (0x40 | reg)
        auto readSt25Reg = [](uint8_t reg) -> uint8_t {
            Wire.beginTransmission(0x50);
            Wire.write(0x40 | (reg & 0x3F));
            if (Wire.endTransmission(false) != 0) return 0xFF;
            if (Wire.requestFrom((uint8_t)0x50, (uint8_t)1) != 1) return 0xFF;
            return Wire.read();
        };
        icId    = readSt25Reg(0x3F); // REG_IC_IDENTITY
        opCtrl  = readSt25Reg(0x02); // REG_OPERATION_CONTROL
        modeDef = readSt25Reg(0x03); // REG_MODE_DEFINITION
        bool chipOk = (((icId >> 3) & 0x1F) == 5);
        bool rfOk   = (((opCtrl >> 7) & 1) == 1) && (((opCtrl >> 3) & 1) == 1);

        Serial.printf("  -> REG_IC_IDENTITY (0x3F)      : 0x%02X (type=%d, rev=%d) %s\n",
                      icId, (icId >> 3) & 0x1F, icId & 0x07,
                      chipOk ? "[OK: ST25R3916確認]" : "[WARN: チップID不一致]");
        Serial.printf("  -> REG_OPERATION_CONTROL (0x02): 0x%02X (EN=%d, RX_EN=%d, TX_EN=%d)\n",
                      opCtrl, (opCtrl >> 7) & 1, (opCtrl >> 6) & 1, (opCtrl >> 3) & 1);
        Serial.printf("  -> REG_MODE_DEFINITION (0x03)  : 0x%02X\n", modeDef);

        Serial.println("DIAG_ROW|拡張ベース PORT A ＆ NFC通信|I2C 0x50 (SDA=G38, SCL=G39)|" + String(chipOk ? "O" : "X") + "|ST25R3916 チップ応答確認 (ID=0x" + String(icId, HEX) + ")");
        Serial.println("DIAG_ROW|NFC アンテナ電波出力 (13.56MHz)|FeliCa (NFC-F) モード / OP_CTRL=0x" + String(opCtrl, HEX) + "|" + String(rfOk ? "O" : "X") + "|" + (rfOk ? "RFキャリア送受信 ON (EN=1, RX=1, TX=1)" : "アンテナ出力がOFFになっています"));
    } else {
        Serial.println("DIAG_ROW|拡張ベース PORT A ＆ NFC通信|I2C 0x50 (SDA=G38, SCL=G39)|X|応答なし (エラーコード=" + String(i2cErr) + ")。拡張ベースとPORT Aの赤いケーブルを奥まで挿し直してください");
        Serial.println("DIAG_ROW|NFC アンテナ電波出力 (13.56MHz)|FeliCa (NFC-F) モード|X|NFCリーダー未接続のため電波出力なし");
    }

    // 3. Wi-Fi 接続状態テスト（すでに接続済みなら0秒で即◯、未接続かつ保存SSIDがある場合のみ最大3.5秒試行）
    Serial.println("[DIAG 3/4] Wi-Fi 接続状態確認...");
    if (WiFi.status() != WL_CONNECTED && savedSsid.length() > 0) {
        Serial.println("DIAG_ROW|Wi-Fi ネットワーク|保存SSID: " + savedSsid + "|-|⏳ Wi-Fi 接続確認中（タイムアウト 3.5秒）...");
        WiFi.mode(WIFI_STA);
        WiFi.setTxPower(WIFI_POWER_15dBm);
        WiFi.begin(savedSsid.c_str(), savedPass.c_str());
        unsigned long wStart = millis();
        while (millis() - wStart < 3500) {
            if (WiFi.status() == WL_CONNECTED) break;
            delay(100);
        }
    }

    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("DIAG_ROW|Wi-Fi ネットワーク|保存SSID: " + WiFi.SSID() + "|O|接続成功 (IP: " + WiFi.localIP().toString() + " / http://studyspace.local)");
    } else if (savedSsid.length() == 0) {
        Serial.println("DIAG_ROW|Wi-Fi ネットワーク|保存SSID: (未設定)|X|Wi-Fi がまだ設定されていません（インストーラーで設定を書き込んでください）");
    } else {
        Serial.println("DIAG_ROW|Wi-Fi ネットワーク|保存SSID: " + savedSsid + "|X|接続タイムアウト（3.5秒以内に応答なし：2.4GHz帯のSSIDとパスワードを確認してください）");
    }

    // 4. 5秒間のカードかざしライブテスト（タイムアウト5秒）
    Serial.println("[DIAG 4/4] 5秒間カード読み取りテスト中... 今すぐリーダーにICカードをかざしてください！");
    unsigned long scanStart = millis();
    bool cardFound = false;
    while (millis() - scanStart < 5000) {
        if (i2cErr == 0) {
            Units.update();
            String idm = pollNfcCardIdm();
            if (idm.length() > 0) {
                Serial.println("  ✅ [DIAG CARD DETECTED!] IDm/UID = " + idm);
                Serial.println("DIAG_ROW|ICカードかざし読取テスト|待機時間: 最大5秒 (FeliCa 0xFFFF/0x0003/0xFE00)|O|カード読取成功！ IDm: " + idm);
                buzzer.play(SoundPattern::ENTRY_OK);
                unsigned long tWait = millis();
                while (millis() - tWait < 350) { buzzer.update(); delay(5); }
                cardFound = true;
                break;
            }
        }
        delay(20);
    }
    if (!cardFound) {
        if (i2cErr == 0) {
            Serial.println("  ℹ️ 5秒間以内にカードが検出されませんでした。");
            Serial.println("DIAG_ROW|ICカードかざし読取テスト|タイムアウト: 5秒間|X|5秒以内にカードが検出されませんでした（テスト中にかざすと◯になります）");
        } else {
            Serial.println("DIAG_ROW|ICカードかざし読取テスト|タイムアウト: 5秒間|X|NFCリーダー未接続のためスキップ");
        }
    }
    Serial.println("DIAG_DONE");
    Serial.println("==========================================");
    Serial.println(" [DIAG] ハードウェア診断完了");
    Serial.println("==========================================\n");
}

// ============================================================================
// USBシリアル経由での初期設定コマンド受信 (PCインストーラー setup.exe / setup.command 連携用)
// フォーマット: STUDYSPACE_SET|<term_name>|<ssid>|<pass>|<server_url>|<buzzer_on(1/0)>
// ============================================================================
void checkSerialConfigCommand() {
    if (!Serial.available()) return;

    String line = Serial.readStringUntil('\n');
    line.trim();
    if (!line.startsWith("STUDYSPACE_SET|")) {
        if (line == "STUDYSPACE_INFO") {
            Serial.println("STUDYSPACE_READY|" + deviceId + "|" + terminalName + "|" + serverBaseUrl);
        } else if (line == "STUDYSPACE_DIAG" || line == "STUDYSPACE_TEST") {
            runHardwareDiagnostics();
        } else if (line == "STUDYSPACE_SCAN") {
            int n = WiFi.scanNetworks(false, false);
            for (int i = 0; i < n; i++) {
                String s = WiFi.SSID(i);
                if (s.length() > 0 && !s.startsWith(SETUP_AP_SSID_PREFIX)) {
                    Serial.printf("WIFI_24G|%s|%d|%d\n", s.c_str(), (int)WiFi.RSSI(i), (int)WiFi.channel(i));
                }
            }
            WiFi.scanDelete();
            Serial.println("WIFI_SCAN_DONE");
        }
        return;
    }

    // パイプ区切りで5項目をパース
    int p1 = line.indexOf('|');
    int p2 = line.indexOf('|', p1 + 1);
    int p3 = line.indexOf('|', p2 + 1);
    int p4 = line.indexOf('|', p3 + 1);
    int p5 = line.indexOf('|', p4 + 1);

    if (p1 < 0 || p2 < 0 || p3 < 0 || p4 < 0 || p5 < 0) {
        Serial.println("STUDYSPACE_ERR|Invalid format");
        return;
    }

    String newTermName  = line.substring(p1 + 1, p2);
    String newSsid      = line.substring(p2 + 1, p3);
    String newPass      = line.substring(p3 + 1, p4);
    String newServerUrl = line.substring(p4 + 1, p5);
    String newBuzzerStr = line.substring(p5 + 1);

    newTermName.trim();
    newSsid.trim();
    newServerUrl.trim();
    if (newServerUrl.endsWith("/")) {
        newServerUrl.remove(newServerUrl.length() - 1);
    }
    bool newBuzzerOn = (newBuzzerStr != "0");

    prefs.begin("studyspace", false);
    prefs.putString("term_name", newTermName);
    prefs.putString("ssid", newSsid);
    prefs.putString("pass", newPass);
    if (newServerUrl.length() > 0) {
        prefs.putString("server_url", newServerUrl);
    }
    prefs.putBool("buzzer_on", newBuzzerOn);
    prefs.putBool("name_sync", true);
    prefs.end();

    Serial.println("STUDYSPACE_OK|" + deviceId + "|" + newTermName);
    buzzer.stop();
    blinkLedStartup(0, 50, 0, 3, 100);
    delay(500);
    ESP.restart();
}

// ============================================================================
// スマホ・PC向け Web設定＆リアルタイムテスト画面（http://192.168.4.1）
// ============================================================================
void handleApiStatus() {
    String wifiState = (WiFi.status() == WL_CONNECTED)
        ? ("接続中 (" + WiFi.SSID() + " / " + WiFi.localIP().toString() + ")")
        : "設定モード待機中 (192.168.4.1)";
    String json = "{";
    json += "\"device_id\":\"" + escapeJson(deviceId) + "\",";
    json += "\"terminal_name\":\"" + escapeJson(terminalName) + "\",";
    json += "\"nfc_status\":\"" + escapeJson(nfcPortStatus) + "\",";
    json += "\"wifi_status\":\"" + escapeJson(wifiState) + "\",";
    json += "\"last_idm\":\"" + escapeJson(uiLastIdm) + "\",";
    json += "\"last_result\":\"" + escapeJson(uiLastResult) + "\",";
    json += "\"touch_seq\":" + String(uiTouchSeq);
    json += "}";
    webServer.send(200, "application/json; charset=utf-8", json);
}

void handleApiTestBuzzer() {
    buzzer.begin(BUZZER_PIN, BUZZER_LEDC_CHANNEL, BUZZER_LEDC_RES_BIT, true);
    buzzer.play(SoundPattern::ENTRY_OK);
    showTimedLed(0, 60, 0, 800);
    uiLastResult = "🔊 ブザーテスト音（ピロリ♪）を再生しました";
    uiTouchSeq++;
    webServer.send(200, "application/json; charset=utf-8", "{\"status\":\"ok\"}");
}

void refreshCachedSsidOptions() {
    int n = WiFi.scanNetworks(false, false);
    String opts = "";
    for (int i = 0; i < n; ++i) {
        String s = WiFi.SSID(i);
        if (s.length() > 0 && !s.startsWith(SETUP_AP_SSID_PREFIX)) {
            String escaped = escapeHtml(s);
            opts += "<option value=\"" + escaped + "\">" + escaped + " (" + String(WiFi.RSSI(i)) + " dBm)</option>";
        }
    }
    WiFi.scanDelete();
    cachedSsidOptions = opts;
}

void handlePortalRescan() {
    if (isSetupPortalMode) {
        WiFi.mode(WIFI_AP_STA);
        delay(50);
    }
    refreshCachedSsidOptions();
    if (isSetupPortalMode) {
        WiFi.mode(WIFI_AP);
    }
    webServer.sendHeader("Location", "http://192.168.4.1/", true);
    webServer.send(302, "text/plain", "");
}

void handlePortalRoot() {
    // 重要：ここで WiFi.scanNetworks() を呼ぶと SoftAP の電波が約3秒途切れて
    // iOS/Android の自動ポップアップ（キャプティブポータル）がタイムアウトするため、
    // 事前キャッシュ済みの cachedSsidOptions を使用して即座に（数msで）HTMLを返す。
    String ssidOptions = cachedSsidOptions;

    String html = R"rawliteral(<!DOCTYPE html>
<html lang="ja">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>StudySpace リーダー設定＆テスト</title>
<style>
  body { font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; background: #0f172a; color: #f8fafc; margin: 0; padding: 16px; }
  .card { max-width: 460px; margin: 0 auto 16px; background: #1e293b; border-radius: 14px; padding: 20px; box-shadow: 0 10px 25px rgba(0,0,0,0.4); border: 1px solid rgba(56,189,248,0.25); }
  h1 { font-size: 1.2rem; margin: 0 0 6px; color: #38bdf8; }
  h2 { font-size: 1.05rem; margin: 0 0 10px; color: #34d399; }
  .sub { font-size: 0.8rem; color: #94a3b8; margin-bottom: 14px; line-height: 1.5; }
  label { display: block; font-size: 0.84rem; font-weight: 600; color: #cbd5e1; margin: 14px 0 6px; }
  input, select { width: 100%; box-sizing: border-box; padding: 11px 12px; border-radius: 8px; border: 1px solid #334155; background: #0f172a; color: #fff; font-size: 0.95rem; }
  .hint { font-size: 0.75rem; color: #64748b; margin-top: 4px; }
  button { width: 100%; margin-top: 18px; padding: 13px; border: none; border-radius: 10px; background: linear-gradient(135deg, #10b981, #059669); color: #fff; font-size: 0.98rem; font-weight: 700; cursor: pointer; }
  .btn-test { margin-top: 10px; padding: 10px; background: linear-gradient(135deg, #0284c7, #2563eb); font-size: 0.9rem; }
  .badge { display: inline-block; background: rgba(56,189,248,0.15); color: #38bdf8; padding: 4px 10px; border-radius: 6px; font-family: monospace; font-size: 0.8rem; margin-bottom: 10px; }
  .mon-row { display: flex; justify-content: space-between; font-size: 0.82rem; padding: 6px 0; border-bottom: 1px solid rgba(255,255,255,0.06); }
  .mon-box { margin-top: 10px; padding: 12px; border-radius: 10px; background: #0f172a; border: 1px solid rgba(52,211,153,0.4); }
  .idm-val { font-family: monospace; font-size: 1.05rem; font-weight: 700; color: #38bdf8; margin: 4px 0; }
</style>
</head>
<body>
<div class="card" style="border-color: rgba(16,185,129,0.4);">
  <h2>📡 リアルタイム動作モニター ＆ テスト</h2>
  <div class="mon-row"><span>NFCリーダー (PORT A):</span><strong id="st_nfc" style="color:#34d399;">)rawliteral" + escapeHtml(nfcPortStatus) + R"rawliteral(</strong></div>
  <div class="mon-row"><span>ネットワーク状態:</span><strong id="st_wifi" style="color:#cbd5e1;">確認中...</strong></div>
  <div class="mon-box" id="touch_box">
    <div style="font-size:0.75rem;color:#94a3b8;">直近に検知したICカード (リアルタイム更新):</div>
    <div class="idm-val" id="st_idm">--- (カードをタッチしてください) ---</div>
    <div style="font-size:0.82rem;color:#34d399;" id="st_res">)rawliteral" + escapeHtml(uiLastResult) + R"rawliteral(</div>
  </div>
  <button type="button" class="btn-test" onclick="testBuzzer()">🔊 スマホからブザーテスト音を鳴らす</button>
</div>

<div class="card">
  <div class="badge">ID: )rawliteral" + escapeHtml(deviceId) + R"rawliteral( / Ver: )rawliteral" + escapeHtml(String(FIRMWARE_VERSION)) + R"rawliteral(</div>
  <h1>StudySpace カードリーダー設定</h1>
  <p class="sub">設置する拠点名（校舎・教室名）と2.4GHz帯Wi-Fiを設定します。</p>

  <form method="POST" action="/save">
    <label>① 拠点・設置場所名（所属名）</label>
    <input type="text" name="term_name" value=")rawliteral" + escapeHtml(terminalName) + R"rawliteral(" placeholder="例: 那覇校 1F自習室 / StudySpace長田校" required>

    <label>② Wi-Fi SSID（検出された2.4GHz電波から選択 または 手入力） <a href="/rescan" style="color:#38bdf8;font-size:0.75rem;margin-left:6px;text-decoration:none;">🔄 再スキャン</a></label>
    <select onchange="if(this.value) document.getElementById('ssid_input').value=this.value;">
      <option value="">▼ 検出された2.4GHz Wi-Fiから選ぶ...</option>
      )rawliteral" + ssidOptions + R"rawliteral(
    </select>
    <input type="text" id="ssid_input" name="ssid" value=")rawliteral" + escapeHtml(savedSsid) + R"rawliteral(" placeholder="Wi-FiのSSIDを入力（2.4GHz帯）" style="margin-top:8px;">
    <div class="hint">※ATOMS3は2.4GHz帯（-g 等）のみ対応です。上のプルダウンに出ているSSIDを選ぶと確実です。</div>

    <label>③ Wi-Fi パスワード</label>
    <input type="password" name="pass" value=")rawliteral" + escapeHtml(savedPass) + R"rawliteral(" placeholder="Wi-Fiパスワードを入力">

    <label>④ 接続先サーバーURL</label>
    <input type="url" name="server_url" value=")rawliteral" + escapeHtml(serverBaseUrl) + R"rawliteral(" placeholder="https://entry.studyspace.okinawa" required>

    <label>⑤ 音声通知（Unit Buzzer の有無）</label>
    <select name="buzzer_on">
      <option value="1" )rawliteral" + String(buzzerEnabled ? "selected" : "") + R"rawliteral(>有効（Unit Buzzer で音を鳴らす）</option>
      <option value="0" )rawliteral" + String(!buzzerEnabled ? "selected" : "") + R"rawliteral(>無効（ブザー未装着・LEDのみで稼働）</option>
    </select>

    <button type="submit">設定を保存して再起動</button>
  </form>
</div>

<div class="card" style="border-color: rgba(168,85,247,0.45);">
  <h2 style="color:#c084fc;">🔄 ファームウェア更新（無線アップデート）</h2>
  <div class="mon-row"><span>現在のバージョン:</span><strong style="font-family:monospace;color:#f8fafc;">)rawliteral" + escapeHtml(String(FIRMWARE_VERSION)) + R"rawliteral(</strong></div>
  <div class="mon-row"><span>公開中の最新版:</span><strong style="font-family:monospace;color:)rawliteral" + String((otaLatestVer.length() > 0 && otaLatestVer != String(FIRMWARE_VERSION)) ? "#fbbf24" : "#34d399") + R"rawliteral(;">)rawliteral" + escapeHtml(otaLatestVer.length() > 0 ? otaLatestVer : String("未確認")) + R"rawliteral(</strong></div>
  )rawliteral" + (otaLatestBuilt.length() > 0 ? (String("<div class=\"mon-row\"><span>最新版ビルド日時:</span><strong style=\"color:#cbd5e1;\">") + escapeHtml(otaLatestBuilt) + "</strong></div>") : String("")) + R"rawliteral(
  <div class="mon-box" style="border-color: rgba(192,132,252,0.4); margin-top:10px;">
    <div style="font-size:0.84rem;font-weight:700;color:)rawliteral" + String((otaLatestVer.length() > 0 && otaLatestVer != String(FIRMWARE_VERSION)) ? "#fbbf24" : "#34d399") + R"rawliteral(;">)rawliteral" + escapeHtml(otaCheckMsg) + R"rawliteral(</div>
    )rawliteral" + (otaLastStatus.length() > 0 ? (String("<div style=\"font-size:0.78rem;color:#cbd5e1;margin-top:6px;\">前回の更新結果: ") + escapeHtml(otaLastStatus) + "</div>") : String("")) + R"rawliteral(
  </div>
  <form method="POST" action="/ota-check" style="margin:0;">
    <button type="submit" class="btn-test" style="background: linear-gradient(135deg, #475569, #334155);">🔍 最新バージョンを再確認する</button>
  </form>
  <form method="POST" action="/ota-update" style="margin:0;" onsubmit="return confirm('校舎のWi-Fi経由で最新ファームウェアを取得して更新します。\n\n※更新中（約30〜60秒）は電源を抜かないでください。\n開始しますか？');">
    <button type="submit" style="margin-top:10px;background: linear-gradient(135deg, #7c3aed, #4f46e5);">🚀 最新ファームウェアに更新する</button>
  </form>
  <div class="hint" style="margin-top:8px;">※更新ボタンを押すと本体が再起動し、保存済みの校舎Wi-Fiから最新版をダウンロードして書き換えます（Wi-Fi設定や校舎名は消えません）。</div>
</div>
<script>
let lastSeq = -1;
async function pollStatus() {
  try {
    const r = await fetch('/status', {cache:'no-store'});
    if (!r.ok) return;
    const d = await r.json();
    document.getElementById('st_nfc').textContent = d.nfc_status || 'OK';
    document.getElementById('st_wifi').textContent = d.wifi_status || '';
    if (d.last_idm) {
      document.getElementById('st_idm').textContent = 'IDm: ' + d.last_idm;
    }
    document.getElementById('st_res').textContent = d.last_result || '';
    if (lastSeq !== -1 && d.touch_seq !== lastSeq) {
      const box = document.getElementById('touch_box');
      box.style.background = 'rgba(16,185,129,0.25)';
      setTimeout(() => { box.style.background = '#0f172a'; }, 700);
    }
    lastSeq = d.touch_seq;
  } catch (e) {}
}
async function testBuzzer() {
  try { await fetch('/test-buzzer', {method:'POST'}); pollStatus(); } catch (e) {}
}
setInterval(pollStatus, 800);
pollStatus();
</script>
</body>
</html>)rawliteral";

    webServer.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    webServer.sendHeader("Pragma", "no-cache");
    webServer.sendHeader("Expires", "-1");
    webServer.send(200, "text/html; charset=utf-8", html);
}

void handlePortalSave() {
    String newTermName  = webServer.arg("term_name");
    String newSsid      = webServer.arg("ssid");
    String newPass      = webServer.arg("pass");
    String newServerUrl = webServer.arg("server_url");
    bool newBuzzerOn    = (webServer.arg("buzzer_on") != "0");

    newTermName.trim();
    newSsid.trim();
    newServerUrl.trim();
    if (newServerUrl.endsWith("/")) {
        newServerUrl.remove(newServerUrl.length() - 1);
    }

    prefs.begin("studyspace", false);
    prefs.putString("term_name", newTermName);
    prefs.putString("ssid", newSsid);
    prefs.putString("pass", newPass);
    if (newServerUrl.length() > 0) {
        prefs.putString("server_url", newServerUrl);
    }
    prefs.putBool("buzzer_on", newBuzzerOn);
    prefs.putBool("name_sync", true);
    prefs.end();

    String doneHtml = R"rawliteral(<!DOCTYPE html>
<html lang="ja">
<head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>保存完了</title>
<style>body{font-family:sans-serif;background:#0f172a;color:#f8fafc;padding:30px;text-align:center;}.box{max-width:400px;margin:0 auto;background:#1e293b;padding:24px;border-radius:12px;border:1px solid #10b981;}</style>
</head><body><div class="box">
<h2 style="color:#34d399;">✅ 設定を保存しました！</h2>
<p>拠点名: <strong>)rawliteral" + escapeHtml(newTermName) + R"rawliteral(</strong></p>
<p style="font-size:0.88rem;color:#94a3b8;">リーダーを再起動してWi-Fiへ接続し、サーバーへ拠点名を登録します。</p>
</div></body></html>)rawliteral";

    webServer.send(200, "text/html; charset=utf-8", doneHtml);
    buzzer.stop();
    delay(1500);
    ESP.restart();
}

void handleOtaCheck() {
    if (savedSsid.length() == 0 && WiFi.status() != WL_CONNECTED) {
        String errHtml = R"rawliteral(<!DOCTYPE html><html lang="ja"><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Wi-Fi未設定</title>
<style>body{font-family:sans-serif;background:#0f172a;color:#f8fafc;padding:24px;text-align:center;}.box{max-width:420px;margin:0 auto;background:#1e293b;padding:22px;border-radius:12px;border:1px solid #f59e0b;}a{display:inline-block;margin-top:14px;padding:10px 18px;border-radius:8px;background:#0284c7;color:#fff;text-decoration:none;font-weight:700;}</style>
</head><body><div class="box"><h2 style="color:#fbbf24;">⚠️ 校舎のWi-Fiが未設定です</h2>
<p style="font-size:0.88rem;color:#cbd5e1;">先に設定画面で校舎の2.4GHz Wi-Fiを保存して接続してから、バージョン確認を行ってください。</p>
<a href="/">設定画面へ戻る</a></div></body></html>)rawliteral";
        webServer.send(200, "text/html; charset=utf-8", errHtml);
        return;
    }

    // 通常Wi-Fi稼働中 (studyspace.local等) から開いている場合はその場で即確認
    if (!isSetupPortalMode && WiFi.status() == WL_CONNECTED) {
        checkLatestFirmwareVersion(8000, false);
        webServer.sendHeader("Location", "/", true);
        webServer.send(302, "text/plain", "");
        return;
    }

    // 設定モード (192.168.4.1) の場合は再起動して校舎Wi-Fiで確認後、自動で白点灯の設定モードへ戻る
    prefs.begin("studyspace", false);
    prefs.putInt("ota_action", 1);
    prefs.end();

    String html = R"rawliteral(<!DOCTYPE html><html lang="ja"><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>最新版を確認中</title>
<style>body{font-family:sans-serif;background:#0f172a;color:#f8fafc;padding:24px;text-align:center;}.box{max-width:420px;margin:0 auto;background:#1e293b;padding:22px;border-radius:12px;border:1px solid #38bdf8;}</style>
</head><body><div class="box">
<h2 style="color:#38bdf8;">🔍 最新バージョンを確認しています...</h2>
<p style="font-size:0.9rem;color:#e2e8f0;line-height:1.6;">本体がいったん校舎のWi-Fiへ接続して最新情報を取得し、自動で<strong>設定モード（白点灯）</strong>に戻ります。</p>
<p style="font-size:0.84rem;color:#94a3b8;line-height:1.6;">約10〜15秒後に本体ランプが<strong>白点灯</strong>に戻ったら、もう一度スマホを <code>StudySpace-Setup-XXXX</code> に繋いでこの画面を再読み込みしてください。</p>
</div></body></html>)rawliteral";

    webServer.send(200, "text/html; charset=utf-8", html);
    buzzer.stop();
    delay(1200);
    ESP.restart();
}

void handleOtaUpdate() {
    if (savedSsid.length() == 0 && WiFi.status() != WL_CONNECTED) {
        String errHtml = R"rawliteral(<!DOCTYPE html><html lang="ja"><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Wi-Fi未設定</title>
<style>body{font-family:sans-serif;background:#0f172a;color:#f8fafc;padding:24px;text-align:center;}.box{max-width:420px;margin:0 auto;background:#1e293b;padding:22px;border-radius:12px;border:1px solid #f59e0b;}a{display:inline-block;margin-top:14px;padding:10px 18px;border-radius:8px;background:#0284c7;color:#fff;text-decoration:none;font-weight:700;}</style>
</head><body><div class="box"><h2 style="color:#fbbf24;">⚠️ 校舎のWi-Fiが未設定です</h2>
<p style="font-size:0.88rem;color:#cbd5e1;">先に設定画面で校舎の2.4GHz Wi-Fiを保存してから、ファームウェア更新を実行してください。</p>
<a href="/">設定画面へ戻る</a></div></body></html>)rawliteral";
        webServer.send(200, "text/html; charset=utf-8", errHtml);
        return;
    }

    prefs.begin("studyspace", false);
    prefs.putInt("ota_action", 2);
    prefs.putString("ota_status", "⏳ 更新を実行中...");
    prefs.end();

    String html = R"rawliteral(<!DOCTYPE html><html lang="ja"><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>ファームウェア更新開始</title>
<style>body{font-family:sans-serif;background:#0f172a;color:#f8fafc;padding:24px;text-align:center;}.box{max-width:430px;margin:0 auto;background:#1e293b;padding:24px;border-radius:12px;border:1px solid #a855f7;}</style>
</head><body><div class="box">
<h2 style="color:#c084fc;">🚀 ファームウェア更新を開始します！</h2>
<p style="font-size:0.9rem;color:#e2e8f0;line-height:1.6;">本体が再起動し、校舎のWi-Fi経由で最新ファームウェアをダウンロードして書き換えます（約30〜60秒）。</p>
<div style="background:#0f172a;border-radius:8px;padding:12px;margin:12px 0;text-align:left;font-size:0.84rem;color:#cbd5e1;line-height:1.6;">
  ・更新中：ランプが <strong>水色 ⇄ 紫</strong> で高速点滅します<br>
  ・完了時：<strong>ピロリン♪</strong> と鳴り、自動で <strong>うすい青（通常待機）</strong> に戻ります<br>
  ・⚠️ <strong>完了するまで電源を抜かないでください</strong>
</div>
<p style="font-size:0.78rem;color:#94a3b8;">※スマホのWi-Fiはこのまま通常のWi-Fiに戻して大丈夫です。</p>
</div></body></html>)rawliteral";

    webServer.send(200, "text/html; charset=utf-8", html);
    buzzer.stop();
    delay(1200);
    ESP.restart();
}

// RFC 8910 (DHCP Option 114) 用グローバル定数（esp_netif_dhcps_option はポインタ参照を保持するため静的領域が必須）
static const char* CAPTIVE_PORTAL_API_URI = "http://192.168.4.1/capport";

// RFC 8908 Captive Portal API (iOS 14+ / Android 11+ 公式ポップアップ検知JSON)
void handleCaptivePortalApi() {
    webServer.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    webServer.send(200, "application/captive+json", "{\"captive\":true,\"user-portal-url\":\"http://192.168.4.1/\"}");
}

void sendCaptivePortalRedirect() {
    // 重要：最新スマホの HTTPS自動アップグレード や 4G/5G回線逃避 を防ぐため、
    // 302 リダイレクト先は必ずローカルIP (http://192.168.4.1/) を指定する
    webServer.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    webServer.sendHeader("Pragma", "no-cache");
    webServer.sendHeader("Expires", "-1");
    webServer.sendHeader("Location", "http://192.168.4.1/", true);
    webServer.send(302, "text/html", "<html><head><meta http-equiv='refresh' content='0;url=http://192.168.4.1/'></head><body>Redirecting...</body></html>");
}

void registerCaptivePortalRoutes() {
    webServer.on("/", HTTP_GET, handlePortalRoot);
    webServer.on("/capport", HTTP_GET, handleCaptivePortalApi);
    webServer.on("/rescan", HTTP_GET, handlePortalRescan);
    webServer.on("/status", HTTP_GET, handleApiStatus);
    webServer.on("/test-buzzer", HTTP_POST, handleApiTestBuzzer);
    webServer.on("/save", HTTP_POST, handlePortalSave);
    webServer.on("/ota-check", HTTP_POST, handleOtaCheck);
    webServer.on("/ota-update", HTTP_POST, handleOtaUpdate);

    // iOS / macOS / iPadOS キャプティブポータル自動起動エンドポイント
    webServer.on("/hotspot-detect.html", HTTP_GET, sendCaptivePortalRedirect);
    webServer.on("/library/test/success.html", HTTP_GET, sendCaptivePortalRedirect);

    // Android / ChromeOS キャプティブポータル自動起動エンドポイント
    webServer.on("/generate_204", HTTP_GET, sendCaptivePortalRedirect);
    webServer.on("/gen_204", HTTP_GET, sendCaptivePortalRedirect);
    webServer.on("/mobile/status.php", HTTP_GET, sendCaptivePortalRedirect);

    // Windows / Firefox キャプティブポータル自動起動エンドポイント
    webServer.on("/connecttest.txt", HTTP_GET, sendCaptivePortalRedirect);
    webServer.on("/ncsi.txt", HTTP_GET, sendCaptivePortalRedirect);
    webServer.on("/redirect", HTTP_GET, sendCaptivePortalRedirect);
    webServer.on("/canonical.html", HTTP_GET, sendCaptivePortalRedirect);
    webServer.on("/success.txt", HTTP_GET, sendCaptivePortalRedirect);
    webServer.on("/favicon.ico", HTTP_GET, []() {
        webServer.send(204, "text/plain", "");
    });

    webServer.onNotFound([]() {
        if (!isSetupPortalMode) {
            handlePortalRoot();
            return;
        }
        String host = webServer.hostHeader();
        host.toLowerCase();
        if (host.startsWith("192.168.4.1") || host.startsWith("studyspace.local")) {
            handlePortalRoot();
        } else {
            sendCaptivePortalRedirect();
        }
    });
}

void startSetupPortal() {
    buzzer.stop();
    webServer.stop();
    isSetupPortalMode = true;
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(true);
    delay(50);

    // SoftAP起動前にSTAモードで1回だけ2.4GHz Wi-Fiをスキャンしてキャッシュしておく
    WiFi.mode(WIFI_STA);
    refreshCachedSsidOptions();

    // Arduino-ESP32 v3.x 鉄則：純粋な WIFI_AP モードで softAPConfig を softAP より先に実行
    WiFi.mode(WIFI_AP);
    IPAddress apIp(192, 168, 4, 1);
    IPAddress netMask(255, 255, 255, 0);
    WiFi.softAPConfig(apIp, apIp, netMask);

    String apSsid = String(SETUP_AP_SSID_PREFIX) + deviceId.substring(deviceId.length() - 4);
    WiFi.softAP(apSsid.c_str());
    delay(150);

    // RFC 8910 (DHCP Option 114: Captive Portal URI) を DHCPサーバーへ設定（iOS / Android 公式自動検知）
#ifdef ESP_NETIF_CAPTIVEPORTAL_URI
    esp_netif_t* apNetif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (apNetif != nullptr) {
        esp_netif_dhcps_stop(apNetif);
        esp_err_t optErr = esp_netif_dhcps_option(
            apNetif,
            ESP_NETIF_OP_SET,
            ESP_NETIF_CAPTIVEPORTAL_URI,
            (void*)CAPTIVE_PORTAL_API_URI,
            strlen(CAPTIVE_PORTAL_API_URI)
        );
        esp_netif_dhcps_start(apNetif);
        Serial.printf("[PORTAL] DHCP Option 114 (RFC 8910) set: %s (err=0x%x)\n", CAPTIVE_PORTAL_API_URI, (int)optErr);
    }
#endif

    dnsServer.setTTL(300);
    dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
    dnsServer.start(53, "*", apIp);

    MDNS.begin("studyspace");

    registerCaptivePortalRoutes();
    webServer.begin();

    setLedColor(20, 35, 60);

    Serial.println("\n==========================================");
    Serial.println(" [SETUP MODE] スマホWeb設定モード起動中");
    Serial.println("  1. スマホのWi-Fiで「" + apSsid + "」に接続");
    Serial.println("  2. 設定画面が自動でポップアップ（または通知）されます");
    Serial.println("     (手動で開く場合: http://192.168.4.1)");
    Serial.println("==========================================");
}

// ============================================================================
// PORT A (I2C) バスロック解除＆ST25R3916 (Unit NFC) 自動初期化
// ソフトリセット直後などに ST25R3916 が SDA を握ったままの場合に SCL クロック9発で解放する
// ============================================================================
void recoverI2cBus(int sdaPin, int sclPin) {
    pinMode(sdaPin, INPUT_PULLUP);
    pinMode(sclPin, OUTPUT);
    for (int c = 0; c < 12; c++) {
        digitalWrite(sclPin, LOW);
        delayMicroseconds(10);
        digitalWrite(sclPin, HIGH);
        delayMicroseconds(10);
    }
    // STOP コンディション生成
    pinMode(sdaPin, OUTPUT);
    digitalWrite(sdaPin, LOW);
    delayMicroseconds(10);
    digitalWrite(sclPin, HIGH);
    delayMicroseconds(10);
    digitalWrite(sdaPin, HIGH);
    delayMicroseconds(10);
}

bool initNfcUnit() {
    if (nfcInitialized) {
        Wire.beginTransmission(0x50);
        if (Wire.endTransmission() == 0) {
            return true;
        }
        nfcInitialized = false;
    }

    auto cfg = nfcUnit.config();
    cfg.mode = m5::nfc::NFC::F;
    cfg.vdd_voltage_5V = true; // Grove PORT A は 5V 給電
    nfcUnit.config(cfg);

    // Atomic Port ABC Base PORT A 標準 (SDA=G38, SCL=G39) と 本体側面 Grove (SDA=G2, SCL=G1)
    const int sdaCandidates[] = { PORTA_BASE_SDA_PIN, PORTA_SIDE_SDA_PIN };
    const int sclCandidates[] = { PORTA_BASE_SCL_PIN, PORTA_SIDE_SCL_PIN };
    const char* labels[] = {
        "Atomic Port ABC Base PORT A (SDA=G38, SCL=G39)",
        "ATOMS3 Lite Side Grove Port (SDA=G2, SCL=G1)"
    };

    for (int i = 0; i < 2; i++) {
        Serial.printf("[NFC] Trying %s...\n", labels[i]);
        Wire.end();
        recoverI2cBus(sdaCandidates[i], sclCandidates[i]);
        delay(15);
        Wire.begin(sdaCandidates[i], sclCandidates[i], 400000U);
        Wire.beginTransmission(0x50);
        if (Wire.endTransmission() == 0) {
            bool addedOk = nfcUnitAdded ? true : Units.add(nfcUnit, Wire);
            if (addedOk) {
                nfcUnitAdded = true;
                if (Units.begin()) {
                    nfcInitialized = true;
                    Serial.printf("[OK] ST25R3916 Unit NFC connected on %s.\n", labels[i]);
                    nfcPortStatus = String("✅ 正常接続 (") + labels[i] + ")";
                    return true;
                }
            }
        }
    }

    // 最後に PORT A 標準 (G38/G39) に戻しておく（後で再接続された際に即検出できるようにする）
    Wire.end();
    recoverI2cBus(PORTA_BASE_SDA_PIN, PORTA_BASE_SCL_PIN);
    Wire.begin(PORTA_BASE_SDA_PIN, PORTA_BASE_SCL_PIN, 400000U);
    nfcInitialized = false;
    nfcPortStatus = "❌ 未検出 (PORT A配線を確認してください)";
    return false;
}

// ============================================================================
// Wi-Fi接続（保存済みSSIDを最優先で直接接続し、非同期スキャンでシリアル応答を阻害しない）
// ============================================================================
bool tryConnectSingleSsid(const String& targetSsid, const String& targetPass, unsigned long timeoutMs) {
    if (targetSsid.length() == 0) return false;

    Serial.printf("[WIFI] Async scanning 2.4GHz channels for SSID: %s...\n", targetSsid.c_str());
    WiFi.scanNetworks(true, false); // 非同期スキャンで起動中もシリアル診断に即応答可能にする

    unsigned long scanStart = millis();
    int n = WIFI_SCAN_RUNNING;
    while (millis() - scanStart < 3500) {
        checkSerialConfigCommand();
        if (digitalRead(BTN_PIN) == LOW) {
            WiFi.scanDelete();
            Serial.println("\n[BUTTON] Setup mode requested during boot.");
            return false;
        }
        n = WiFi.scanComplete();
        if (n >= 0) break;
        delay(20);
    }

    int bestIdx = -1;
    int bestRssi = -999;
    if (n > 0) {
        for (int i = 0; i < n; i++) {
            if (WiFi.SSID(i) == targetSsid) {
                if (WiFi.RSSI(i) > bestRssi) {
                    bestRssi = WiFi.RSSI(i);
                    bestIdx = i;
                }
            }
        }
    }

    if (bestIdx >= 0) {
        int32_t ch = WiFi.channel(bestIdx);
        uint8_t* bssid = WiFi.BSSID(bestIdx);
        Serial.printf("[WIFI] Found '%s' on 2.4GHz Channel %d (RSSI %d dBm). Connecting with BSSID lock ", targetSsid.c_str(), (int)ch, bestRssi);
        WiFi.begin(targetSsid.c_str(), targetPass.c_str(), ch, bssid, true);
    } else {
        Serial.printf("[WIFI] '%s' not seen in quick scan, trying direct WiFi.begin() ", targetSsid.c_str());
        WiFi.begin(targetSsid.c_str(), targetPass.c_str());
    }
    WiFi.scanDelete();

    unsigned long start = millis();
    while (millis() - start < timeoutMs) {
        checkSerialConfigCommand();
        if (WiFi.status() == WL_CONNECTED) {
            Serial.println("\n[WIFI] Connected!");
            Serial.println("  - Connected SSID : " + WiFi.SSID());
            Serial.println("  - IP Address     : " + WiFi.localIP().toString());
            return true;
        }
        if (digitalRead(BTN_PIN) == LOW) {
            Serial.println("\n[BUTTON] Setup mode requested during boot.");
            return false;
        }
        blinkLedStartup(0, 0, 45, 1, 200);
        Serial.print(".");
    }
    Serial.printf("\n[WIFI] Connection to '%s' timed out (status=%d).\n", targetSsid.c_str(), (int)WiFi.status());
    return false;
}

bool connectToMultiWifi(unsigned long timeoutMs = 7000) {
    WiFi.disconnect(true);
    delay(100);
    WiFi.mode(WIFI_STA);
    // AtomS3 Lite (StampS3) 内蔵3Dアンテナの反射による接続失敗を防ぐ安定化設定
    WiFi.setTxPower(WIFI_POWER_15dBm);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);

    // 1. 保存されたSSIDがある場合は2.4GHzチャンネルとBSSIDを特定して確実に接続
    if (savedSsid.length() > 0) {
        if (tryConnectSingleSsid(savedSsid, savedPass, timeoutMs)) {
            return true;
        }
        // もし末尾が -g / -a 等でペアの2.4GHz SSIDが存在する場合の自動フォールバック
        String altSsid = "";
        if (savedSsid.endsWith("-g")) {
            altSsid = savedSsid.substring(0, savedSsid.length() - 2) + "-a";
        } else if (savedSsid.endsWith("-a")) {
            altSsid = savedSsid.substring(0, savedSsid.length() - 2) + "-g";
        } else if (savedSsid.indexOf("-G-") > 0) {
            altSsid = savedSsid;
            altSsid.replace("-G-", "-A-");
        } else if (savedSsid.indexOf("-A-") > 0) {
            altSsid = savedSsid;
            altSsid.replace("-A-", "-G-");
        }
        if (altSsid.length() > 0) {
            Serial.printf("[WIFI] Trying paired 2.4GHz SSID fallback: %s\n", altSsid.c_str());
            if (tryConnectSingleSsid(altSsid, savedPass, 10000)) {
                return true;
            }
        }
    }

    // 2. 事前登録リスト（config.h）がある場合のフォールバック
    bool hasDefaultAp = false;
    for (int i = 0; i < DEFAULT_WIFI_COUNT; i++) {
        if (strlen(DEFAULT_WIFI_LIST[i].ssid) > 0 && String(DEFAULT_WIFI_LIST[i].ssid) != "YOUR_DEV_WIFI") {
            wifiMulti.addAP(DEFAULT_WIFI_LIST[i].ssid, DEFAULT_WIFI_LIST[i].password);
            hasDefaultAp = true;
        }
    }

    if (!hasDefaultAp || savedSsid.length() > 0) {
        return false;
    }

    Serial.print("[WIFI] Scanning & connecting to default Wi-Fi list ");
    unsigned long start = millis();
    while (millis() - start < timeoutMs) {
        checkSerialConfigCommand();
        if (wifiMulti.run(8000) == WL_CONNECTED) {
            Serial.println("\n[WIFI] Connected!");
            Serial.println("  - Connected SSID : " + WiFi.SSID());
            Serial.println("  - IP Address     : " + WiFi.localIP().toString());
            return true;
        }
        if (digitalRead(BTN_PIN) == LOW) {
            Serial.println("\n[BUTTON] Setup mode requested during boot.");
            return false;
        }
        blinkLedStartup(0, 0, 45, 1, 200);
        Serial.print(".");
    }

    Serial.println("\n[WIFI] Connection timed out.");
    return false;
}

// ============================================================================
// サーバーへの起動通知・拠点名登録 (POST /api/reader/ping)
// ============================================================================
void sendPingToServer() {
    if (WiFi.status() != WL_CONNECTED) return;

    String url = serverBaseUrl + "/api/reader/ping";
    HTTPClient http;

    WiFiClientSecure secureClient;
    WiFiClient plainClient;

    if (url.startsWith("https://")) {
        secureClient.setInsecure();
        http.begin(secureClient, url);
    } else {
        http.begin(plainClient, url);
    }

    http.addHeader("Content-Type", "application/json");
    http.addHeader("Accept", "application/json");
    http.addHeader("X-Device-Id", deviceId);

    String payload = "{\"device_id\":\"" + escapeJson(deviceId) + "\"";
    if (terminalName.length() > 0) {
        payload += ",\"name\":\"" + escapeJson(terminalName) + "\"";
        if (nameNeedSync) {
            payload += ",\"update_name\":true";
        }
    }
    payload += "}";

    int httpCode = http.POST(payload);

    if (httpCode >= 200 && httpCode < 300) {
        String res = http.getString();
        Serial.printf("[PING OK] (%d): %s\n", httpCode, res.c_str());

        if (nameNeedSync) {
            prefs.begin("studyspace", false);
            prefs.putBool("name_sync", false);
            prefs.end();
            nameNeedSync = false;
        }
        showTimedLed(0, 40, 0, 400);
    } else {
        Serial.printf("[PING ERR] HTTP %d\n", httpCode);
        showTimedLed(40, 15, 0, 600);
    }

    http.end();
}

// ============================================================================
// カードタッチ打刻送信 (POST /api/reader/touch)
// 結果に応じて非ブロッキング音声通知 (buzzer.play) と非ブロッキングLED表示を発火
// ============================================================================
void sendTouchToServer(const String& idm) {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[WIFI] Reconnecting via WiFiMulti...");
        if (wifiMulti.run() != WL_CONNECTED) {
            buzzer.play(SoundPattern::WARNING_ERROR);
            showTimedLed(60, 0, 0, 1000);
            return;
        }
    }

    // 通信開始：黄色点灯
    setLedColor(35, 25, 0);

    String url = serverBaseUrl + "/api/reader/touch";
    HTTPClient http;

    WiFiClientSecure secureClient;
    WiFiClient plainClient;

    if (url.startsWith("https://")) {
        secureClient.setInsecure();
        http.begin(secureClient, url);
    } else {
        http.begin(plainClient, url);
    }

    http.setTimeout(6000);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Accept", "application/json");
    http.addHeader("X-Device-Id", deviceId);

    String payload = "{\"idm\":\"" + idm + "\",\"device_id\":\"" + escapeJson(deviceId) + "\"";
    if (terminalName.length() > 0) {
        payload += ",\"terminal_name\":\"" + escapeJson(terminalName) + "\"";
    }
    payload += "}";

    Serial.printf("[TOUCH] POST %s -> %s\n", url.c_str(), payload.c_str());

    int httpCode = http.POST(payload);
    String response = http.getString();
    http.end();

    Serial.printf("[TOUCH RES] HTTP %d: %s\n", httpCode, response.c_str());

    if (httpCode == 200) {
        if (response.indexOf("\"type\":\"exit\"") >= 0) {
            // 退室成功：下降する2音 ＋ 水色（シアン）非ブロッキング点灯
            buzzer.play(SoundPattern::EXIT_OK);
            showTimedLed(0, 45, 55, 1200);
            uiLastResult = "✅ 退室打刻成功 (サーバー記録完了)";
        } else {
            // 入室成功：上昇する2音 ＋ 緑色非ブロッキング点灯
            buzzer.play(SoundPattern::ENTRY_OK);
            showTimedLed(0, 60, 0, 1200);
            uiLastResult = "✅ 入室打刻成功 (サーバー記録完了)";
        }
    } else if (httpCode == 404) {
        buzzer.play(SoundPattern::WARNING_ERROR);
        showTimedLed(60, 0, 0, 1000);
        uiLastResult = "⚠️ 未登録のカードです (管理画面の新規会員登録で自動入力されます)";
    } else {
        // 停止中端末(403) / API通信失敗：低い警告音を2回 ＋ 赤色非ブロッキング点灯
        buzzer.play(SoundPattern::WARNING_ERROR);
        showTimedLed(60, 0, 0, 1000);
        uiLastResult = "⚠️ サーバー通信エラー (HTTP " + String(httpCode) + ")";
    }
    uiTouchSeq++;
}

// ============================================================================
// NFCカード読み取り処理（FeliCa RFキャリア常時ON ＋ 1往復高速SENSF_REQポーリング）
// ============================================================================
String pollNfcCardIdm() {
    m5::nfc::f::PICC piccF{};

    // 1. ワイルドカード (0xFFFF: 全FeliCaカード共通) で1往復ポーリング (SENSF_REQ)
    if (nfcF.polling(piccF, 0xFFFF, m5::nfc::f::RequestCode::None, m5::nfc::f::TimeSlot::Slot4)) {
        std::string idmStr = piccF.idmAsString();
        if (!idmStr.empty()) {
            return String(idmStr.c_str());
        }
    }

    // 2. 交通系IC (0x0003: Suica/PASMO等) / 共通領域 (0xFE00: Edy/学生証等) でもフォールバックポーリング
    if (nfcF.polling(piccF, 0x0003, m5::nfc::f::RequestCode::None, m5::nfc::f::TimeSlot::Slot4)) {
        std::string idmStr = piccF.idmAsString();
        if (!idmStr.empty()) {
            return String(idmStr.c_str());
        }
    }

    if (nfcF.polling(piccF, 0xFE00, m5::nfc::f::RequestCode::None, m5::nfc::f::TimeSlot::Slot4)) {
        std::string idmStr = piccF.idmAsString();
        if (!idmStr.empty()) {
            return String(idmStr.c_str());
        }
    }

    return "";
}

// ============================================================================
// 初期化処理 (setup)
// ============================================================================
void setup() {
    auto cfg = M5.config();
    cfg.internal_imu = false;
    cfg.external_imu = false;
    cfg.internal_rtc = false;
    cfg.external_rtc = false;
    M5.begin(cfg);
    M5.In_I2C.release();
    M5.Ex_I2C.release();
    Serial.begin(115200);
    delay(200);

    pinMode(BTN_PIN, INPUT_PULLUP);
    setLedColor(20, 0, 20); // 起動開始（紫）

    WiFi.mode(WIFI_STA);
    deviceId = buildDeviceId();
    loadSettingsFromNvs();

    // 1. PORT B: Unit Buzzer (U132) の初期化（buzzerEnabled == false の場合はPWM出力を完全無効化）
    buzzer.begin(BUZZER_PIN, BUZZER_LEDC_CHANNEL, BUZZER_LEDC_RES_BIT, buzzerEnabled);

    Serial.println("\n==========================================");
    Serial.println(" StudySpace Standalone Reader (ATOMS3 Lite)");
    Serial.println(" Device ID: " + deviceId);
    Serial.println("==========================================");

    // 起動直後の短いシリアル確認（0.2秒：フラッシュプリセット一括書込対応により高速起動）
    unsigned long serialWaitStart = millis();
    while (millis() - serialWaitStart < 200) {
        checkSerialConfigCommand();
        delay(10);
    }

    // 起動時に本体ボタン(G41)が押されていたら即座にスマホ設定モードへ移行
    if (digitalRead(BTN_PIN) == LOW) {
        initNfcUnit();
        startSetupPortal();
        return;
    }

    // 2. PORT A: ST25R3916 (Unit NFC) を最優先で初期化（リセット後1秒未満でNFC準備完了）
    while (!initNfcUnit()) {
        Serial.println("[ERROR] ST25R3916 Unit NFC (U216) が見つかりません。自動再接続を試行中...");
        for (int cycle = 0; cycle < 3; cycle++) {
            checkSerialConfigCommand();
            if (digitalRead(BTN_PIN) == LOW) {
                startSetupPortal();
                return;
            }
            setLedColor(50, 0, 0);
            for (int i = 0; i < 25; i++) { checkSerialConfigCommand(); delay(10); }
            setLedColor(50, 20, 0);
            for (int i = 0; i < 25; i++) { checkSerialConfigCommand(); delay(10); }
        }
    }

    // 3. Wi-Fi 接続（繋がらなければ自動でスマホWeb設定モードを起動、タイムアウト7秒）
    // ※OTA予約中（更新/再確認）は長めの12秒待機して確実に校舎Wi-Fiへ接続する
    unsigned long wifiBootTimeout = (otaPendingAction != 0) ? 12000 : 7000;
    if (!connectToMultiWifi(wifiBootTimeout)) {
        if (otaPendingAction != 0) {
            prefs.begin("studyspace", false);
            prefs.putInt("ota_action", 0);
            prefs.end();
            if (otaPendingAction == 2) {
                saveOtaStatus("❌ 更新失敗：校舎のWi-Fiに接続できませんでした");
            } else {
                otaCheckMsg = "⚠️ 校舎のWi-Fiに接続できず最新版を確認できませんでした";
                prefs.begin("studyspace", false);
                prefs.putString("ota_chk_msg", otaCheckMsg);
                prefs.end();
            }
            otaPendingAction = 0;
        }
        Serial.println("[WIFI] 利用可能なWi-Fiが見つからないため、スマホWeb設定モードを起動します。");
        startSetupPortal();
        return;
    }

    // 3.5. 予約されたOTAアクションの実行（最優先でフラグを0にクリアして再起動ループを完全防止）
    if (otaPendingAction != 0) {
        int action = otaPendingAction;
        otaPendingAction = 0;
        prefs.begin("studyspace", false);
        prefs.putInt("ota_action", 0);
        prefs.end();

        if (action == 2) {
            // GitHub Releases から最新バイナリをダウンロード＆書き込み（成功すると内部で再起動）
            performFirmwareOtaUpdate();
        } else if (action == 1) {
            // 最新バージョンを再確認してから自動で設定モード（白点灯）へ戻る
            checkLatestFirmwareVersion(8000, true);
            startSetupPortal();
            return;
        }
    }

    setIdleLed();

    // 通常Wi-Fi接続中も同一LAN内のスマホ・PCから http://studyspace.local でリアルタイムモニターを開けるようmDNSとWebサーバーを起動
    MDNS.begin("studyspace");
    registerCaptivePortalRoutes();
    webServer.begin();

    // 4. サーバーへの初回起動Pingはloop()の初回に実行（起動直後のNFC反応と診断コマンド応答を最優先にする）
    pendingBootPing = true;
    pendingInitialOtaCheck = true;
    bootCompleteMs = millis();
    lastBgOtaCheckMs = millis();
}

// ============================================================================
// メインループ (loop) - 非ブロッキング駆動
// ============================================================================
void loop() {
    // 音声通知ステートマシンの非ブロッキング更新（最優先で毎回実行）
    buzzer.update();
    updateLedState();

    // PCのワンクリックインストーラー(setup.exe)からのUSBシリアル初期設定・診断コマンドを最優先監視
    checkSerialConfigCommand();

    // 初回起動Ping（診断コマンドより後に実行し、テストのタイムアウトを防止）
    if (pendingBootPing && !isSetupPortalMode && WiFi.status() == WL_CONNECTED) {
        pendingBootPing = false;
        sendPingToServer();
    }

    // バックグラウンドでの最新ファームウェア確認（起動15秒後に1回 ＋ 以降6時間おき）
    if (!isSetupPortalMode && WiFi.status() == WL_CONNECTED) {
        if (pendingInitialOtaCheck && (millis() - bootCompleteMs >= 15000)) {
            pendingInitialOtaCheck = false;
            lastBgOtaCheckMs = millis();
            checkLatestFirmwareVersion(6000, false);
        } else if (!pendingInitialOtaCheck && (millis() - lastBgOtaCheckMs >= OTA_BG_CHECK_MS)) {
            lastBgOtaCheckMs = millis();
            checkLatestFirmwareVersion(6000, false);
        }
    }

    // スマホWeb設定モード中・通常Wi-Fi稼働中ともにWebモニターリクエストを高頻度で処理
    // （設定モード中はDNSクエリを取りこぼさないよう複数回処理する）
    if (isSetupPortalMode) {
        for (int d = 0; d < 5; d++) {
            dnsServer.processNextRequest();
        }
    }
    webServer.handleClient();

    Units.update();

    // 本体ボタン(G41)の短押し（ブザー鳴動＆Ping送信） / 2秒長押し（スマホ設定モード起動）判定
    if (digitalRead(BTN_PIN) == LOW) {
        unsigned long pressStart = millis();
        while (digitalRead(BTN_PIN) == LOW) {
            buzzer.update();
            if (millis() - pressStart >= 2000) {
                // 校舎Wi-Fiに接続中なら、Wi-Fiを切る直前に最新バージョンを最大8秒間確認してメモする
                if (!isSetupPortalMode && WiFi.status() == WL_CONNECTED) {
                    blinkLedStartup(0, 45, 55, 2, 100);
                    checkLatestFirmwareVersion(8000, true);
                }
                blinkLedStartup(20, 35, 60, 3, 120);
                startSetupPortal();
                return;
            }
            delay(10);
        }
        if (millis() - pressStart > 50) {
            Serial.println("[BUTTON] Short press -> Testing buzzer & sending manual ping...");
            buzzer.play(SoundPattern::CARD_READ);
            sendPingToServer();
        }
    }

    // NFCカードのポーリング検出（設定モード中はDNS/HTTP応答を最優先にするため200msおきに間引く）
    static unsigned long lastPortalNfcPollMs = 0;
    String detectedIdm = "";
    if (!isSetupPortalMode || (millis() - lastPortalNfcPollMs >= 200)) {
        lastPortalNfcPollMs = millis();
        detectedIdm = pollNfcCardIdm();
    }

    if (detectedIdm.length() > 0) {
        unsigned long now = millis();
        if (detectedIdm != lastIdm || (now - lastTouchTime) > TOUCH_COOLDOWN_MS) {
            lastIdm = detectedIdm;
            lastTouchTime = now;

            // 1. ブザー有効時のみカード読み取り音（短い単音）を再生
            if (buzzer.isEnabled()) {
                buzzer.play(SoundPattern::CARD_READ);
                unsigned long waitTone = millis();
                while (millis() - waitTone < 65) {
                    buzzer.update();
                    delay(2);
                }
            }

            Serial.println("[CARD DETECTED] IDm/UID: " + detectedIdm);
            uiLastIdm = detectedIdm;
            uiTouchSeq++;
            if (!isSetupPortalMode && WiFi.status() == WL_CONNECTED) {
                uiLastResult = "⏳ サーバーへ打刻通信中...";
                sendTouchToServer(detectedIdm);
            } else {
                // オフライン・設定モード中もテスト用に成功音と緑LEDで反応させる
                uiLastResult = "✅ カード読取テスト成功 (オフライン/設定モード中)";
                buzzer.play(SoundPattern::ENTRY_OK);
                showTimedLed(0, 60, 0, 1000);
            }
        }
    }

    delay(isSetupPortalMode ? 2 : 15);
}
