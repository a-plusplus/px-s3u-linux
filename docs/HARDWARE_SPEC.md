# PX-S3U ハードウェア仕様 & 制御プロトコル

本ドキュメントでは、PLEX 製 USB 3波（ISDB-T / ISDB-S）デジタルTVチューナー **PX-S3U** について、実機検証により確定したハードウェア構成、固有レジスタ仕様、TS ストリーム開通シーケンス、およびドロップ防止（URB 端数処理）の仕様をまとめます。

---

## 1. ハードウェア構成

PX-S3U は ASICEN 製 USB ブリッジおよび TS 暗号化チップと、東芝製復調器を組み合わせたシングルチューナー機（3波排他受信）です。

| コンポーネント | 型番 | I2C アドレス / 接続 | 役割・固有仕様 |
|---|---|---|---|
| **USB ブリッジ MCU** | ASICEN **AS11 / ASV5211** | USB (EP `0x81` Bulk IN) | 8051 系コア。USB 通信制御、I2C ブリッジ、PID フィルタ、TS パケット Bulk 転送（Pipe 0）。起動時にファームウェアロード必須。 |
| **TS 暗号化 / カード IC** | ASICEN **ASIE5606** (Unit 0) | I2C `0x4a` (8bit: `0x94`) | TS ゲート制御およびホスト間 DES 暗号化。チップリビジョンは `raw: 0x06` (`decoded: 0x03`)。**GPIO mask `0x11` トグルパルスによるハードウェアリセット解除が必須。** |
| **復調 IC (Demodulator)** | 東芝 **TC90512** | 地上波: `0x30`<br>衛星: `0x32` | ISDB-T（地上波）および ISDB-S（衛星）復調器。地デジ受信時に衛星側 reg `0x14 = 0x20`（UHF バンドセレクタ）の設定が必要。 |
| **地上波シリコンチューナー** | Fitipower **FC0012** | I2C `0xc6` (TC90512 リピータ経由) | 地上デジタル放送受信。 |
| **衛星シリコンチューナー** | シャープ系衛星チューナー | I2C `0xc0` (TC90512 SAT `0x32` リピータ `0xfe` 経由) | BS / CS 衛星放送受信。4 パケット構成（5B ➜ 2B ➜ 10ms wait ➜ 3B ➜ 2B）で選局。 |

### USB VID / PID 遷移

```text
[通電直後 / コールドブート]
  VID: 0x1738 / PID: 0x5211 (ASICEN AUSBDTV Bootloader)
      │
      ▼ ファームウェア (as11loader.bin) 転送 (詳細は FIRMWARE_PROTOCOL.md 参照)
[ファームウェア起動後 / ウォーム状態]
  VID: 0x0B06 / PID: 0x0001 (PLEX PX-S3U Operational DTV Device)
```

---

## 2. PX-S3U 固有パラメータ・レジスタ一覧

他の ASICEN 系マルチチューナー機（PX-W3U3 等）とは異なる、PX-S3U 固有の確定パラメータです。

| 対象 | レジスタ / コマンド | 確定値 | 目的・注意事項 |
|---|---|---|---|
| **AS11 USB** | `bRequest 0x08` (GPIO) | `val=0x11, mask=0x11` | **必須:** High ➜ Low ➜ High のトグルパルスで ASIE5606 ハードウェアリセットを解除 |
| **AS11 USB** | `bRequest 0x08` (GPIO) | `mask=0x20` | LNB 15V 電源制御（`0x20`: 15V ON / `0x00`: 0V OFF）。集合住宅・共聴環境保護のためデフォルト OFF 推奨 |
| **ASIE5606** | I2C `0x4a` リビジョン | `raw: 0x06` (`decoded: 0x03`) | PX-S3U 専用リビジョン（未知 ID ガード解除が必要） |
| **ASIE5606** | I2C `0x4a` reg `0x10..0x1f` | 16B Link Seed | ホスト間 DES 暗号化（Transport Transform V7）用の 16 バイトシード書き込み |
| **ASIE5606** | I2C `0x4a` reg `0x05` | `0xb0` | TS 出力ゲート全開放（Bit 7 有効化 + Bit 5 衛星 + Bit 4 地上波） |
| **TC90512 (SAT)** | I2C `0x32` reg `0x14` | `0x20` | UHF 帯 RF バンドセレクタ（地上波受信時に必須） |
| **TC90512 (TER)** | I2C `0x30` reg `0xb0` | `(val & 0x0f) == 0x09` | 地上波 OFDM フルシンクロック判定 |
| **TC90512 (SAT)** | I2C `0x32` reg `0xc3` | `(val & 0x10) == 0x00` | 衛星 ISDB-S フルシンクロック判定 |
| **TC90512 (TS 出力)** | 衛星選局時 | SAT `0x1c=0x00`, `0x1f=0x00`, `0x03=0x01`<br>TER `0x1d=0x01` | 衛星 TS 出力有効化 ＋ 地上波 TS 出力無効化（バス衝突防止） |
| **AS11 USB** | `bRequest 0x18` (SysCtrl) | reg `0x06` = `0x0e` | AS11 内部 TS FIFO バッファの取り込み有効化 |
| **AS11 USB** | `bRequest 0x05` (CFWrite) | reg `0x41`/`0x43` = `{0x1f, 0xff}` | PID 境界レジスタ（全 PID `0x0000`〜`0x1fff` 通過） |
| **AS11 USB** | `bRequest 0x05` (CFWrite) | reg `0x40` = `0x07` ➜ `0x0f` | Filter Input ON (`0x07`) ➜ Filter Run ON (`0x0f`) |
| **AS11 USB** | `bRequest 0x06` (StartDSC) | Pipe 0 | データストリーム制御の開始要求 |
| **USB Bulk IN** | EP `0x81` (Pipe 0) | 8 本 × 96,256B URB | ストリーム開始前に先行キューイングして FIFO オーバーフローを防止 |

---

## 3. TS ストリーム開通シーケンス（確定手順）

TS パケットを確実に開通させるためのハードウェア制御順序です。**AS11 側のストリーム開始（StartDSC / Filter Run ON）前にホスト側 USB Bulk URB を先行投入しておくこと**が重要です。

```mermaid
sequenceDiagram
    autonumber
    participant Host as Host (recpx)
    participant USB as AS11 (USB Bridge)
    participant ASIC as ASIE5606 (Crypto IC)
    participant Demod as TC90512 / Tuner

    Host->>USB: GPIO Power-up & ASIE5606 Reset Toggle (mask 0x11)
    Note over Host,USB: 衛星かつ個別パラボラ時のみ LNB 15V ON (GPIO mask 0x20)
    Host->>Demod: TC90512 / Tuner Init & Tune (地デジ時は SAT 0x14=0x20)
    Note over Demod: Lock 待機 (5ms ポーリング / TER: 0xb0&0x0f==0x09, SAT: 0xc3&0x10==0x00)
    Host->>USB: bRequest 0x1a (16B Random Link Seed 取得)
    Note over Host: Transport Transform V7 の XOR 状態 & DES 鍵を導出
    Host->>USB: SysCtrl 0x06 = 0x0e (TS FIFO Enable)
    Host->>USB: cmd 0x09 (Channel 0 Filter Reset)
    Host->>USB: CF 0x41/0x43 = {0x1f, 0xff} (PID All-Pass)
    Host->>USB: CF 0x40 = 0x07 (Filter Input ON)
    rect rgb(230, 245, 230)
    Note over Host,USB: 【重要】ストリーム開始前にホスト側 URB を先行投入
    Host->>USB: libusb_submit_transfer (8本 × 96,256B URBs)
    end
    Host->>USB: cmd 0x06 (StartDSC on Pipe 0)
    Host->>USB: CF 0x40 = 0x0f (Filter Run ON)
    Host->>ASIC: I2C 0x4a reg 0x10..0x1f = Link Seed (16B 書き込み)
    Host->>ASIC: I2C 0x4a reg 0x05 = 0xb0 (TS Output Gate 全開放)
    Host->>ASIC: cmd 0x13 reg 0x01 = 0x80 (Start Enc Output)
    Note over USB,Host: EP 0x81 より TS ストリーム受信開始
    Host->>Host: URB 端数キャリーオーバー結合 ➜ DES 復号 ➜ (任意) B25 復号
```

---

## 4. URB 境界の端数キャリーオーバー処理（ドロップゼロ化仕様）

### 4.1 背景
AS11 から EP `0x81` 経由で到着する USB Bulk 転送（1 URB = 96,256 バイト = 188B × 512 パケット相当）は、ハードウェアの送出タイミングによって **必ずしも 188 バイトの TS パケット境界ぴったりで区切られるとは限りません**。

URB スロット末尾で 188 バイトに満たない端数（1〜187 バイト）を破棄してしまうと、次の URB 先頭に残ったパケット残余も同期バイト `0x47` 探索で破棄されるため、**約 511 パケット（1 URB）ごとに 1 パケットの周期的ドロップ（約 0.27%）** が発生します。

### 4.2 確定対策
受信処理スレッド（writer 側）に最大 188 バイトの **キャリーオーバーバッファ（`carry_buffer`）** を設けます：

1. 前回 URB の末尾で 188 バイト未満の端数が残った場合、破棄せず `carry_buffer` に退避する。
2. 次回 URB 到着時、`carry_buffer` のデータと新 URB 先頭データを結合し、完全な 188 バイトパケットを復元してから同期検証（`0x47`）および DES 復号を行う。
3. これにより、長時間連続受信（数百万パケット規模）でも **パケットドロップ 0 件** を維持できます。

---

## 5. チャンネル切り替え（ザッピング）最適化の要点

- **電源投入・リセット待ち時間:** 必要最小限（合計 ~70ms）へ最適化。
- **ロックポーリング間隔:** `5ms` 間隔でのポーリングにより、実測で衛星ロック `60〜75ms`（初回 TS 約 0.8〜0.9 秒）、地上波ロック `240〜310ms`（初回 TS 約 1.3〜1.4 秒）を達成。
- **クリーン終了:** シグナル受信時に未完了 URB を即時キャンセルし、`pending_transfers == 0` までイベントループを回して安全に解放することで、約 0.5〜0.6 秒で USB インターフェースを完全解放。連続切り替え時の USB STALL やデバイス占有残りを防止。

---

## 6. ソフトウェアアーキテクチャ

`recpx`（[`tools/recpx/recpx.cpp`](../tools/recpx/recpx.cpp)）はカーネルドライバ（DKMS / `.ko`）を一切必要とせず、Linux 標準の `usbfs` / `libusb-1.0` 経由でハードウェアを直接制御する単一バイナリです。

```text
+-------------------------------------------------------------------+
| ユーザー空間 (User Space)                                         |
|  recpx (単一バイナリ CLI)                                         |
|   ├─ フロントエンド制御 (AS11 GPIO, TC90512, FC0012, 衛星チューナー)|
|   ├─ AS11 TS ゲート & 非同期 URB リングバッファ + 端数キャリー処理|
|   ├─ リアルタイム DES 復号 (Transport Transform V7 / OpenSSL)     |
|   └─ [任意: --b25] B25 デスクランブル (libaribb25 / libpcsclite)  |
+-------------------------------------------------------------------+
                               │ libusb-1.0
+-------------------------------------------------------------------+
| カーネル空間: 標準 usbcore / usbfs (専用カーネルドライバ不要)     |
+-------------------------------------------------------------------+
                               ▼
                 [ PX-S3U (VID:0B06 PID:0001) ]
```

---

## 7. 謝辞・参考文献

- **[Khronos31/asicen-userland](https://github.com/Khronos31/asicen-userland):** AS11 / ASIE5606 アーキテクチャおよび Transport Transform 基礎解析の先行知見。
- 暗号化アルゴリズムの詳細については [TRANSPORT_CRYPTO.md](TRANSPORT_CRYPTO.md) を、ファームウェア転送プロトコルについては [FIRMWARE_PROTOCOL.md](FIRMWARE_PROTOCOL.md) を参照してください。
