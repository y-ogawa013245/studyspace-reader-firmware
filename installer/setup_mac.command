#!/bin/bash
# StudySpace ATOMS3 カードリーダー セットアップスクリプト (macOS用)

cd "$(dirname "$0")"
CORE_DIR="./.core"
if [ ! -d "$CORE_DIR" ]; then
  CORE_DIR="."
fi

echo "========================================================"
echo "  StudySpace ATOMS3 カードリーダー セットアップ (macOS)"
echo "========================================================"
echo ""

# 1. USBシリアルポートの検出
PORTS=$(ls /dev/cu.usbmodem* /dev/cu.usbserial* 2>/dev/null)
if [ -z "$PORTS" ]; then
  echo "⚠️  ATOMS3 Lite のUSBポートが見つかりません。"
  echo "   USB Type-C ケーブルでMacに接続してから再実行してください。"
  read -p "Enterキーで終了..."
  exit 1
fi

PORT=$(echo "$PORTS" | head -n 1)
echo "✅ 検出されたUSBポート: $PORT"
echo ""

echo "実行メニューを選択してください:"
echo "  [1] 初期設定・ファームウェアのインストール (通常セットアップ)"
echo "  [2] ハードウェア診断テストのみ実行 (ブザー音・拡張ベース・NFCカード読取確認)"
read -p "選択 [1/2] (デフォルト: 1): " MODE_SELECT
echo ""

if [ "$MODE_SELECT" = "2" ]; then
  echo "⏳ ハードウェア診断テストを実行しています（ブザー音が鳴り、8秒間カードタッチを待機します）..."
  python3 -m pip install --quiet pyserial 2>/dev/null
  python3 - <<EOF
import time
import serial
with serial.Serial("$PORT", 115200, timeout=1) as ser:
    time.sleep(0.3)
    ser.reset_input_buffer()
    ser.write(b"STUDYSPACE_DIAG\n")
    deadline = time.time() + 12
    while time.time() < deadline:
        line = ser.readline().decode("utf-8", errors="ignore").strip()
        if line:
            print("[DIAG]", line)
            if "Card Scan Timeout" in line or "CARD DETECTED" in line:
                time.sleep(0.5)
                while ser.in_waiting:
                    print("[DIAG]", ser.readline().decode("utf-8", errors="ignore").strip())
                break
EOF
  echo ""
  read -p "Enterキーで終了..."
  exit 0
fi

read -p "① 拠点・設置場所名を入力 (例: 那覇校 1F自習室): " TERM_NAME
if [ -z "$TERM_NAME" ]; then
  TERM_NAME="StudySpace リーダー"
fi

read -p "② Wi-Fi SSID (2.4GHz帯 / 空欄時は事前登録リストを使用): " WIFI_SSID
read -p "③ Wi-Fi パスワード: " WIFI_PASS
read -p "④ サーバーURL [https://entry.studyspace.okinawa]: " SERVER_URL
if [ -z "$SERVER_URL" ]; then
  SERVER_URL="https://entry.studyspace.okinawa"
fi
read -p "⑤ Unit Buzzer で効果音を鳴らしますか？ [Y/n]: " BUZZER_ANS
BUZZER_ON="1"
if [[ "$BUZZER_ANS" =~ ^[Nn]$ ]]; then
  BUZZER_ON="0"
fi

# ファームウェア (.bin) が同梱されている場合は初期設定プリセット (0x670000) をバイナリ内に埋め込んで esptool で一括書き込み
if [ -f "$CORE_DIR/firmware_merged.bin" ]; then
  echo ""
  echo "⏳ ATOMS3 Lite にファームウェアと初期設定を一括で書き込んでいます..."
  python3 -m pip install --quiet esptool pyserial 2>/dev/null
  PRESET_BIN="/tmp/studyspace_fw_$$.bin"
  python3 - <<EOF
with open("$CORE_DIR/firmware_merged.bin", "rb") as f:
    data = bytearray(f.read())
cmd = f"STUDYSPACE_SET|${TERM_NAME}|${WIFI_SSID}|${WIFI_PASS}|${SERVER_URL}|${BUZZER_ON}\n".encode("utf-8")
off = 0x670000
if len(data) >= off + 4096:
    data[off:off+4096] = b"\xFF" * 4096
    data[off:off+len(cmd)] = cmd
    data[off+len(cmd)] = 0
with open("$PRESET_BIN", "wb") as f:
    f.write(data)
EOF
  python3 -m esptool --chip esp32s3 --port "$PORT" --baud 460800 --before default_reset --after hard_reset write_flash 0x0 "$PRESET_BIN"
  rm -f "$PRESET_BIN"
  sleep 2
fi

echo ""
echo "⏳ 拠点名・Wi-Fi設定を ATOMS3 本体メモリへ保存しています..."
python3 - <<EOF
import time, sys
try:
    import serial
    with serial.Serial("$PORT", 115200, timeout=4) as ser:
        time.sleep(0.4)
        cmd = f"STUDYSPACE_SET|${TERM_NAME}|${WIFI_SSID}|${WIFI_PASS}|${SERVER_URL}|${BUZZER_ON}\n"
        ser.write(cmd.encode("utf-8"))
        deadline = time.time() + 4
        while time.time() < deadline:
            line = ser.readline().decode("utf-8", errors="ignore").strip()
            if line:
                print("[ATOMS3]", line)
                if line.startswith("STUDYSPACE_OK|"):
                    break
except Exception as e:
    print("Serial config notice:", e)
EOF

echo ""
echo "========================================================"
echo "  ✅ ATOMS3 カードリーダーのセットアップが完了しました！"
echo "  拠点名: $TERM_NAME"
echo "========================================================"
read -p "Enterキーでウィンドウを閉じます..."
