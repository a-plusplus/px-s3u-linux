# PX-S3U ファームウェア仕様 & USB 転送プロトコル仕様書

本ドキュメントでは、PX-S3U（ASICEN AS11 / ASV5211）のファームウェア構造と、コールドブート時にホストから USB 経由で転送するプロトコルの確定仕様をまとめます。

---

## 1. ファームウェア概要

PX-S3U は通電直後のコールドブート状態では EEPROM から最小限のブートローダーのみを実行しており、メインファームウェアを持たない状態で USB バス上に現れます。ホスト側ローダー（[`firmware/as11loader.c`](../firmware/as11loader.c)）が USB コントロール転送経由でファームウェアを RAM にロードすることで、チューナーデバイスとして再列挙（Re-enumeration）されます。

- **ファイル名**: `as11loader.bin`（※プロプライエタリなバイナリのためリポジトリには同梱していません）
- **抽出元**: 公式 Linux ドライバ `loader.ko` の `.data` セクション内 `FirmBin` シンボル
- **サイズ**: 16,384 バイト（16 KB / `0x4000`）
- **SHA256**: `b45d510200a1690b3ca358d93de13f40e1d3567b663c17e773349ad96f597aa8`
- **抽出スクリプト**: [`firmware/extract_firmware.py`](../firmware/extract_firmware.py)

---

## 2. USB 列挙シーケンス

```text
[電源投入 / コールドブート]
   │
   ▼
1. VID: 0x1738 / PID: 0x5211 として認識 (ブートローダーモード)
   │
   ▼ ホストが USB Control Transfer でファームウェア (4ステージ) を転送
   │
2. 最終パケット (bRequest=0xAC) の受信によりデバイス内部で CPU リセットが発火
   │  ※ 必要に応じてホストから USB ポートリセット (USBDEVFS_RESET) を発行
   ▼ 一旦 USB バスから切断 (Disconnect)
   │
3. VID: 0x0B06 / PID: 0x0001 として再認識 (稼働モード)
```

---

## 3. USB 転送プロトコル詳細

公式ローダーの解析および実機検証により確定したコントロール転送パラメータです。

### 3.1 コントロール転送ヘッダー

| フィールド | 値 | 説明 |
|---|---|---|
| **`bmRequestType`** | `0x40` | Host to Device, Vendor Request, Recipient Device |
| **`bRequest`** | `0xAB` / `0xAC` | `0xAB`: 通常データ書き込み<br>`0xAC`: 最終チャンク書き込み ＆ 実行開始トリガー |
| **`wValue`** | メモリアドレス (`uint16_t`) | デバイス内書き込み開始アドレス（リトルエンディアン） |
| **`wIndex`** | `0x5399` (`uint16_t`) | `FirmwareStartAddr`（ファームウェア実行開始ベクタアドレス） |
| **`wLength`** | チャンク長 (`uint16_t`) | 1 回の転送バイト数（最大 512 バイト = `0x200`） |

---

### 3.2 4 段階の転送ステージ

ファームウェア 16KB は全領域を連続転送するのではなく、チップ内部のメモリマップに合わせて 4 つのステージに分けて転送します。

```text
[as11loader.bin (16KB)]
0x0000 ┌───────────────────┐
       │ Stage 1 (3072 B)  │ ──> デバイス RAM 0x0000 へ書き込み (6チャンク, bRequest=0xAB)
0x0C00 ├───────────────────┤
       │ (未使用 / 空白)   │
0x2000 ├───────────────────┤
       │ Stage 2 (1024 B)  │ ──> デバイス RAM 0x2000 へ書き込み (2チャンク, bRequest=0xAB)
0x2400 ├───────────────────┤
       │ (未使用 / 空白)   │
0x2800 ├───────────────────┤
       │ Stage 3 (4096 B)  │ ──> デバイス RAM 0x2800 へ書き込み (8チャンク, bRequest=0xAB)
0x3800 ├───────────────────┤
       │ Stage 4 (2048 B)  │ ──> デバイス RAM 0x3800 へ書き込み (4チャンク, 最終回 bRequest=0xAC)
0x4000 └───────────────────┘
```

各ステージの詳細パラメータ：

| ステージ | バイナリオフセット | デバイス内書込アドレス | 転送サイズ | チャンク分割 (512B単位) | `bRequest` |
|---|---|---|---|---|---|
| **Stage 1** | `0x0000` | `0x0000` | 3,072 バイト (`0x0C00`) | 512B × 6 回 | `0xAB` |
| **Stage 2** | `0x2000` | `0x2000` | 1,024 バイト (`0x0400`) | 512B × 2 回 | `0xAB` |
| **Stage 3** | `0x2800` | `0x2800` | 4,096 バイト (`0x1000`) | 512B × 8 回 | `0xAB` |
| **Stage 4** | `0x3800` | `0x3800` | 2,048 バイト (`0x0800`) | 512B × 3 回 (`0xAB`) ＋ **1 回 (`0xAC`)** | 初回 3 回 `0xAB`,<br>最終回 `0xAC` |

---

## 4. 実装例 (libusb 疑似コード)

実際の `as11loader.c` では外部ライブラリ依存を避けるため Linux `usbfs` (`ioctl(fd, USBDEVFS_CONTROL, ...)`) を直接使用していますが、`libusb` で実装する場合は以下の通りです。

```c
#define FW_START_ADDR 0x5399

int download_firmware(libusb_device_handle *dev, const uint8_t *fw_bin) {
    struct {
        uint16_t offset;
        uint16_t size;
    } stages[] = {
        { 0x0000, 0x0C00 },
        { 0x2000, 0x0400 },
        { 0x2800, 0x1000 },
        { 0x3800, 0x0800 },
    };

    for (int s = 0; s < 4; s++) {
        uint16_t remain = stages[s].size;
        uint16_t addr   = stages[s].offset;

        while (remain > 0) {
            uint16_t chunk = (remain > 512) ? 512 : remain;
            uint8_t req = (s == 3 && remain == chunk) ? 0xAC : 0xAB;

            int ret = libusb_control_transfer(
                dev,
                0x40,                           /* bmRequestType */
                req,                            /* bRequest */
                addr,                           /* wValue: RAM write address */
                FW_START_ADDR,                  /* wIndex: 0x5399 */
                (unsigned char *)&fw_bin[addr], /* data */
                chunk,                          /* wLength */
                2000                            /* timeout ms */
            );
            if (ret < 0) {
                /* 最終チャンク (0xAC) 送信直後にデバイスが即リセット・切断された場合、
                 * LIBUSB_ERROR_NO_DEVICE / LIBUSB_ERROR_IO / LIBUSB_ERROR_PIPE は正常挙動 */
                if (req == 0xAC &&
                    (ret == LIBUSB_ERROR_NO_DEVICE ||
                     ret == LIBUSB_ERROR_IO ||
                     ret == LIBUSB_ERROR_PIPE)) {
                    break;
                }
                return ret;
            }

            addr   += chunk;
            remain -= chunk;
        }
    }
    return 0;
}
```
