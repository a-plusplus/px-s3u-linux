# px-s3u-linux

PLEX 製 USB 3波（ISDB-T / ISDB-S）デジタル TV チューナー **PX-S3U** を、カーネルモジュール（DKMS）不要で現代の Linux 環境（Kernel 6.x+）から利用するためのユーザースペース録画ツール（`recpx`）およびファームウェアローダー（`as11loader`）です。

## 主な機能 (Features)

- **カーネルドライバ不要**: `libusb-1.0` による完全ユーザースペース制御のため、カーネルアップデートによるビルド破損を回避できます。
- **Transport Transform V7 リアルタイム復号**: デバイス〜ホスト間の独自 DES 暗号化ストリームをリアルタイム復号し、標準 MPEG-2 TS を出力します。
- **B25 デスクランブル対応**: `libaribb25` / `libpcsclite` によるオンザフライ復号（`--b25`）に対応し、Mirakurun 等へ単一バイナリで直接組み込めます（`USE_B25=0` で最小ビルドも可能）。
- **ドロップ防止設計**: URB 境界の端数キャリーオーバー処理により、長時間連続受信時の周期的パケットドロップを防止します。
- **柔軟な運用形態**: Docker / Mirakurun コンテナ完結型およびベアメタル（`udev` 自動初期化）の両方に対応しています。

## 動作環境 (Requirements)

- **対象ハードウェア**: PLEX PX-S3U（コールド ID: `1738:5211` / ウォーム ID: `0b06:0001`）
- **対象 OS**: Linux（Ubuntu 22.04 / 24.04 LTS、Debian 等、Kernel 6.x+、x86_64 / arm64）
- **ビルド依存パッケージ**（Debian / Ubuntu の例）:
  ```bash
  sudo apt-get update
  sudo apt-get install -y build-essential pkg-config libusb-1.0-0-dev libssl-dev binutils python3
  ```
  - B25 デスクランブルを有効化する場合（デフォルト `USE_B25=1`）は、加えて `libpcsclite-dev` および `libaribb25` が必要です。

## インストール / ビルド (Installation / Build)

### 1. ファームウェアの抽出とローダーのビルド

PX-S3U は通電直後のコールド状態（`1738:5211`）ではファームウェアを保持していません。
`as11loader.bin` はプロプライエタリなバイナリのため本リポジトリには同梱していません。お手元の公式 Linux ドライバパッケージに含まれる `loader.ko` から抽出して使用してください。

```bash
# 1. 公式ドライバ (loader.ko) からファームウェア (16KB) を抽出
python3 firmware/extract_firmware.py /path/to/loader.ko firmware/as11loader.bin

# 2. ファームウェアローダーをビルド & インストール（外部ライブラリ不要）
make -C firmware
sudo make -C firmware install
```

### 2. 録画ツール (`recpx`) のビルド

```bash
# デフォルトビルド（B25 デスクランブル有効）
make -C tools/recpx
sudo make -C tools/recpx install

# 外部デコーダを使う場合の最小ビルド（libusb-1.0 + OpenSSL のみ）
make -C tools/recpx USE_B25=0
sudo make -C tools/recpx install
```

## 使い方 (Usage)

### ファームウェアの転送（初回 / 電源投入後）

```bash
# コールド状態 (1738:5211) の PX-S3U へファームウェアを転送し、ウォーム状態 (0b06:0001) へ昇格
sudo as11loader
```

ベアメタル環境で USB 接続時に自動初期化したい場合は、`udev` ルールを導入できます。

```bash
sudo ./udev/install-udev-rules.sh
```

### 録画・ストリーミング (`recpx`)

```bash
# 地デジ 27ch を 10 秒間録画（暗号化解除済み MPEG-2 TS）
sudo recpx 27 10 output_gr.ts

# B25 デスクランブルを有効にして録画
sudo recpx --b25 27 10 output_gr_b25.ts

# 衛星放送 BS15 を録画（LNB 給電はデフォルト OFF）
sudo recpx BS15 10 output_bs.ts

# 個別パラボラアンテナ向けに LNB 15V 給電を有効化して録画
sudo recpx -l 1 BS15 10 output_bs.ts

# 衛星放送 CS02 を録画
sudo recpx CS02 10 output_cs.ts

# リモート B-CAS (b25-client 等) 経由で標準出力へリアルタイム送出
sudo LD_PRELOAD=/usr/local/lib/b25-client.so \
  B25_SERVER_IP=<B25_SERVER_IP> B25_SERVER_PORT=6900 \
  recpx --b25 BS15 0 - > live.ts
```

### Mirakurun 設定例 (`tuners.yml`)

```yaml
- name: PX-S3U
  types:
    - GR
    - BS
    - CS
  command: recpx --b25 <channel> - -
  isDisabled: false
```

Docker / Mirakurun でのマルチステージビルドやコンテナ完結型構成の詳細は [docs/DOCKER.md](docs/DOCKER.md) を参照してください。

### 連続チャンネル切り替えテスト

```bash
# 地デジ・BS 交互切り替えストレステスト（例: 16 ラウンド）
sudo ./tools/test_zap.sh 16
```

## 構成 (Project Structure)

```text
.
├── docs/                      # 技術仕様書・運用ガイド
│   ├── DOCKER.md              # Docker / Mirakurun コンテナ運用ガイド
│   ├── FIRMWARE_PROTOCOL.md   # ファームウェア構造と USB 転送プロトコル仕様
│   ├── HARDWARE_SPEC.md       # ハードウェア仕様・制御シーケンス・URB 処理
│   └── TRANSPORT_CRYPTO.md    # Transport Transform V7 暗号復号仕様
├── firmware/                  # ファームウェアローダー & 抽出スクリプト
│   ├── Makefile
│   ├── as11loader.c           # ユーザースペース USB ファームウェアローダー
│   └── extract_firmware.py    # loader.ko からのファームウェア抽出スクリプト
├── tools/
│   ├── recpx/                 # 録画 CLI ツール (recpx.cpp, Makefile)
│   └── test_zap.sh            # 連続チャンネル切り替えテストスクリプト
└── udev/                      # ベアメタル向け udev 自動化ルール
    ├── 99-px-s3u.rules
    └── install-udev-rules.sh
```

## 技術ドキュメント (Documentation)

- [docs/DOCKER.md](docs/DOCKER.md) — Docker / Mirakurun 運用ガイド
- [docs/HARDWARE_SPEC.md](docs/HARDWARE_SPEC.md) — ハードウェア構成・レジスタ仕様・TS 開通シーケンス
- [docs/FIRMWARE_PROTOCOL.md](docs/FIRMWARE_PROTOCOL.md) — ファームウェア構造・USB 転送プロトコル仕様
- [docs/TRANSPORT_CRYPTO.md](docs/TRANSPORT_CRYPTO.md) — Transport Transform V7 復号アルゴリズム仕様

## 制限事項 / 注意点 (Limitations)

- ファームウェアファイル（`as11loader.bin`）は同梱していません。利用者が公式ドライバから抽出して配置する必要があります。
- PX-S3U 内蔵 B-CAS スロットの直接制御は未対応です。B25 デスクランブルを行う場合は、外付けスマートカードリーダーまたはリモート B-CAS サーバー（`b25-client` / BonCasServer 等）を利用してください。
- 集合住宅や CATV 共聴環境での機器保護のため、LNB 15V 電源供給はデフォルト OFF です。個別パラボラアンテナ環境でのみ `-l 1` を指定してください。

## 謝辞 (Acknowledgments)

本プロジェクトの開発にあたり、以下のオープンソースプロジェクトの解析知見を参考にさせていただきました。

- [Khronos31/asicen-userland](https://github.com/Khronos31/asicen-userland) (GPL-2.0)
- [Till0196/coax](https://github.com/Till0196/coax) (Apache-2.0 OR GPL-2.0-or-later)

## ライセンス (License)

This project is licensed under the [MIT License](LICENSE).
