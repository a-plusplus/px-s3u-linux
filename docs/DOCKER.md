# PX-S3U Docker / コンテナ運用ガイド

本ドキュメントでは、Docker コンテナ（Mirakurun / mirakc など）環境で **PX-S3U** を運用するための構成パターンと設定例を解説します。

---

## 1. 運用アーキテクチャの比較

PX-S3U は、電源投入直後や USB 接続直後はコールド状態（Vendor ID `1738:5211`）となっており、ファームウェア（`as11loader.bin`）を転送することでウォーム状態（Vendor ID `0b06:0001`）へ昇格して動作します。

Docker 環境での運用には、**コンテナ完結型（推奨）** と **ホスト OS 連携型** の 2 つのアプローチがあります。

```text
【パターン A: コンテナ完結型 (Self-Contained) - 推奨】
+-------------------------------------------------------------+
| Docker Container (Mirakurun)                                |
|  entrypoint.sh                                              |
|   ├─ as11loader (コールド検知時にファーム自動投入)          |
|   └─ mirakurun                                              |
|        └─ recpx (TS 受信ストリーミング / B25 復号)          |
+-------------------------------------------------------------+
          ▲
          │ /dev/bus/usb マウント (privileged: true)
+-------------------------------------------------------------+
| Host OS (Linux / NAS)                                       |
|  * Docker 以外のツールや udev ルールのインストールは一切不要|
+-------------------------------------------------------------+

【パターン B: ホスト OS 連携型 (Host-Delegated)】
+-------------------------------------------------------------+
| Docker Container (Mirakurun)                                |
|  mirakurun ──> recpx (ウォームデバイス 0b06:0001 のみを利用)|
+-------------------------------------------------------------+
          ▲
          │ /dev/bus/usb マウント (非特権 or video グループ共有)
+-------------------------------------------------------------+
| Host OS (Linux)                                             |
|  udev rules (99-px-s3u.rules) ──> /usr/local/bin/as11loader |
|  * 抜き差し時もホスト側で即座にウォーム化                   |
+-------------------------------------------------------------+
```

---

## 2. パターン A: コンテナ完結型 (Self-Contained) の構築手順

ホスト OS（Ubuntu、Debian、Alpine、NAS 等）に変更を加えず、`docker compose up` だけで完結させるポータブルな構成です。

### 2.1 `entrypoint.sh` の実装

コンテナ起動スクリプト（`entrypoint.sh`）の先頭で `as11loader` を実行します。すでにウォーム状態（`0b06:0001`）の場合でも安全にスキップされる設計（冪等）となっています。

```bash
#!/bin/bash
set -e

# ==============================================================================
# PX-S3U / HDUS ファームウェア自動初期化
# ==============================================================================
if [ -x /usr/local/bin/as11loader ] || [ -x /usr/local/sbin/as11loader ]; then
    LOADER=$(command -v as11loader || echo "/usr/local/sbin/as11loader")
    echo "Initializing PX-S3U firmware with ${LOADER}..."
    "${LOADER}" || echo "Warning: as11loader returned non-zero (device may already be initialized or not connected)."
fi

# Mirakurun の起動
exec "$@"
```

> [!TIP]
> `as11loader` は、実行ファイルと同一のディレクトリ、カレントディレクトリ、`/lib/firmware/as11loader.bin` などを自動探索します。`as11loader` と `as11loader.bin` を同じディレクトリ（例: `/usr/local/bin`）に配置しておけば引数なしで自動検出・初期化できます。

---

### 2.2 `Dockerfile` 例 (Multi-Stage Build)

Mirakurun イメージに `recpx` および `as11loader` を組み込むマルチステージビルドの例です。
`recpx` はデフォルト（`USE_B25=1`）で `libaribb25` / `libpcsclite` をリンクして B25 デスクランブルを内包します。外部デコーダを使う場合は `make -C tools/recpx USE_B25=0` で最小ビルド（`libusb-1.0` + `libcrypto` のみ）も可能です。

```dockerfile
# ------------------------------------------------------------------------------
# Stage 1: Build recpx & as11loader
# ------------------------------------------------------------------------------
FROM ubuntu:24.04 AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    pkg-config \
    libusb-1.0-0-dev \
    libssl-dev \
    libpcsclite-dev \
    git \
    ca-certificates \
 && rm -rf /var/lib/apt/lists/*

# ※ B25 内包ビルド (USE_B25=1) を行う場合は、事前に libaribb25 を導入してください。
#    外部デコーダ構成の場合は下記のビルドコマンドに USE_B25=0 を指定します。

WORKDIR /src
COPY . /src/

# recpx および as11loader のビルド
RUN make -C tools/recpx USE_B25=0 \
 && make -C firmware

# ------------------------------------------------------------------------------
# Stage 2: Mirakurun Runtime
# ------------------------------------------------------------------------------
FROM chinachu/mirakurun:latest

# ランタイム依存パッケージの導入
RUN apt-get update && apt-get install -y --no-install-recommends \
    libusb-1.0-0 \
    libssl3 \
 && rm -rf /var/lib/apt/lists/*

# バイナリとファームウェアの配置
# ※ as11loader.bin は公式ドライバ (loader.ko) から事前抽出したものを用意してください
COPY --from=builder /src/tools/recpx/recpx /usr/local/bin/recpx
COPY --from=builder /src/firmware/as11loader /usr/local/bin/as11loader
COPY as11loader.bin /usr/local/bin/as11loader.bin

# entrypoint スクリプトのコピー
COPY entrypoint.sh /entrypoint.sh
RUN chmod +x /entrypoint.sh /usr/local/bin/recpx /usr/local/bin/as11loader

ENTRYPOINT ["/entrypoint.sh"]
CMD ["npm", "start"]
```

---

### 2.3 `docker-compose.yml` の設定

コールド（`1738:5211`）からウォーム（`0b06:0001`）への USB 再列挙（再接続）をコンテナ内から確実に追従させるため、`privileged: true` と `/dev/bus/usb` のマウントを指定します。

```yaml
services:
  mirakurun:
    image: my-mirakurun:latest
    container_name: mirakurun
    restart: unless-stopped
    privileged: true
    devices:
      - /dev/bus/usb:/dev/bus/usb
    volumes:
      - /dev/bus/usb:/dev/bus/usb
      - ./opt:/opt
      - ./config:/usr/local/etc/mirakurun
    ports:
      - "40772:40772"
    # リモート B-CAS (b25-remote 等) をコンテナ全体で使う場合は環境変数で指定可能
    # environment:
    #   - LD_PRELOAD=/usr/local/lib/b25-client.so
    #   - B25_SERVER_IP=<B25_SERVER_IP>
    #   - B25_SERVER_PORT=6900
```

---

### 2.4 Mirakurun 設定 (`tuners.yml`)

コンテナ内の `/usr/local/etc/mirakurun/tuners.yml` に以下のように設定します（`recpx` が B25 デスクランブルを内包しているため、外部ラッパー不要で直接登録可能です）。

#### ローカルスマートカードリーダー利用時（またはコンテナ環境変数でリモート B-CAS 設定時）
```yaml
- name: PX-S3U
  types:
    - GR
    - BS
    - CS
  command: recpx --b25 <channel> - -
  isDisabled: false
```

#### コマンド単位でリモート B-CAS サーバー (BonCasServer / `b25-remote` 等) を指定する場合
Mirakurun は `command` をシェル経由ではなく直接 `spawn` するため、環境変数を渡す際は `/usr/bin/env` を先頭に明示します。

```yaml
- name: PX-S3U
  types:
    - GR
    - BS
    - CS
  command: /usr/bin/env LD_PRELOAD=/usr/local/lib/b25-client.so B25_SERVER_IP=<B25_SERVER_IP> B25_SERVER_PORT=6900 recpx --b25 <channel> - -
  isDisabled: false
```

> [!NOTE]
> - 集合住宅や CATV 共聴アンテナ環境では LNB 給電は不要（デフォルト OFF: 0V）です。
> - 個別パラボラアンテナ環境で 15V 給電が必要な場合は、`command: recpx --b25 -l 1 <channel> - -` と指定してください。

---

## 3. パターン B: ホスト OS 連携型 (Host-Delegated) の構築手順

ベアメタル Linux PC や、USB ケーブルの物理的な抜き差しにも即座に自動復帰させたい場合の構成です。

### 3.1 ホスト側での udev ルールインストール

```bash
# リポジトリルートで実行
sudo ./udev/install-udev-rules.sh
```

このスクリプトにより以下が自動実行されます：
1. `firmware/as11loader` のビルドと `/usr/local/bin/as11loader` へのインストール
2. `as11loader.bin` の `/lib/firmware/as11loader.bin` への配置
3. `/etc/udev/rules.d/99-px-s3u.rules` の配置
4. `udevadm control --reload-rules && udevadm trigger`

### 3.2 動作確認

PX-S3U を USB ポートに接続し、`lsusb` で確認します：

```bash
$ lsusb
...
Bus 001 Device 005: ID 0b06:0001 ASUSTek Computer, Inc. ASUS TV BOX
```

接続直後（1〜2秒以内）に自動で `0b06:0001` として認識されていれば完了です。
この場合、Docker コンテナ側は `privileged: true` にせずとも、ホスト側の権限（`MODE="0666"`）を利用してチューナーにアクセスできます。

---

## 4. トラブルシューティング

### Q1. コンテナ起動時に `as11loader returned non-zero` が出る
- **原因:** USB デバイスが未接続、権限不足、またはファームウェアファイル（`as11loader.bin`）が見つからない状態です（すでにウォーム状態 `0b06:0001` の場合は `as11loader` は正常終了 `0` を返します）。
- **対処:** `lsusb` でデバイス認識状況を確認し、`as11loader.bin` の配置パスと `/dev/bus/usb` のマウント設定を見直してください。

### Q2. `Failed to claim USB interface 0` が発生する
- **原因:** 他のプロセス（既存の `recpx` や別コンテナ、ホスト側のサービス）がすでに USB デバイスを占有しています。
- **対処:** `fuser -v /dev/bus/usb/*/*` や `lsof` でデバイスをオープンしているプロセスを特定し終了してください。
