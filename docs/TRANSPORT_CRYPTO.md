# PX-S3U TS パケット暗号化仕様 (Transport Transform V7)

本ドキュメントでは、PX-S3U（ASICEN ASIE5606 / AS11）の USB 転送区間で適用されるハードウェア独自暗号化 **Transport Transform V7** の確定アルゴリズムと、放送波 B25 復号を含めた二段階復号フローを解説します。

---

## 1. TS パケットの二段階暗号化構造

PX-S3U から放送映像を復元するには、以下の 2 種類の暗号を順番に復号する必要があります。

```text
[放送波受信 (ISDB-T / ISDB-S)]
   │
   ▼
[PX-S3U 内部 (ASIE5606)]
   │ 188B TS パケットの後半 184B に独自 DES 暗号化 (Transport Transform V7)
   ▼ (USB Bulk IN: EP 0x81)
[ホスト PC (recpx)]
   │
   ├─ ① DES 復号 (Transport Transform V7) ➜ 平文 MPEG-2 TS (PAT/PMT 可読・B25 スクランブル状態)
   │
   └─ ② B25 デスクランブル (libaribb25)   ➜ 視聴・録画可能な完全復号 TS
```

- **先頭 4 バイト（TS ヘッダ）:** 暗号化されず平文（先頭同期バイト `0x47` + PID 等）のまま転送されます。
- **後半 184 バイト（ペイロード）:** ASIE5606 によって **Transport Transform V7** で暗号化されています。

---

## 2. Transport Transform V7 の確定アルゴリズム

ホストが AS11 から取得した 16 バイトの Link Seed（`bRequest 0x1a`）から導出した 4 バイトの `xor_state` および 2 つの DES 鍵スケジュール（`ks1_`, `ks2_`）を使用し、188 バイトパケットの後半 184 バイトに対して以下の 2 ステップで復号します。

### 2.1 Step 1: 8 バイト周期 XOR マッピング

ペイロード 184 バイトに対する XOR は単純な 4 バイト巡回ではなく、**8 バイト周期の固定インデックス配列 `{0, 0, 3, 1, 0, 2, 1, 2}`** に従って 4 バイトの `xor_state` を適用します。

```cpp
static constexpr uint8_t kXorPattern[8] = {0, 0, 3, 1, 0, 2, 1, 2};

uint8_t xored[184];
for (size_t i = 0; i < 184; ++i) {
    xored[i] = raw_payload[i] ^ xor_state[kXorPattern[i % 8]];
}
```

### 2.2 Step 2: DES-ECB 前後ブロック分割復号

184 バイト（8 バイト × 23 ブロック）に対する DES-ECB 復号は、偶数/奇数ブロックの交互適用ではなく、**ブロック 16 を境界とする前後分割**で鍵を適用します。

- **ブロック 0 〜 15（16 ブロック = 128 バイト）:** すべて **Key 1 (`ks1_`)** で DES-ECB 復号
- **ブロック 16 〜 22（7 ブロック = 56 バイト）:** すべて **Key 2 (`ks2_`)** で DES-ECB 復号

```cpp
// 先頭 4 バイト (TS ヘッダ) はそのままコピー
std::memcpy(out188, in188, 4);

for (size_t b = 0; b < 23; ++b) {
    DES_cblock in_blk, out_blk;
    std::memcpy(in_blk, &xored[b * 8], 8);

    const DES_key_schedule* ks = (b < 16) ? &ks1_ : &ks2_;
    DES_ecb_encrypt(&in_blk, &out_blk, const_cast<DES_key_schedule*>(ks), DES_DECRYPT);

    std::memcpy(&out188[4 + b * 8], out_blk, 8);
}
```

---

## 3. 復号処理フロー図

```mermaid
flowchart TD
    subgraph Raw ["USB Bulk IN 受信パケット (188B)"]
        H["TS ヘッダ (4B: 0x47 ...)"] --- P["ペイロード (184B: ASIE5606 暗号化)"]
    end

    subgraph Step1 ["Step 1: 8B 周期 XOR 展開 (184B)"]
        X["xored[i] = P[i] ^ xor_state[kXorPattern[i % 8]]\nkXorPattern = {0, 0, 3, 1, 0, 2, 1, 2}"]
    end

    subgraph Step2 ["Step 2: DES-ECB 分割復号 (23 ブロック)"]
        K1["ブロック 0 〜 15 (16 ブロック / 128B)\nDES_ecb_encrypt(..., ks1_, DES_DECRYPT)"]
        K2["ブロック 16 〜 22 (7 ブロック / 56B)\nDES_ecb_encrypt(..., ks2_, DES_DECRYPT)"]
    end

    subgraph Out ["プレーン TS 出力 (188B)"]
        Res["PAT (PID 0) / PMT / PES 平文化完了\n(標準 MPEG-2 TS ➜ 後段 B25 復号へ)"]
    end

    P --> X
    X --> K1
    X --> K2
    H --> Res
    K1 --> Res
    K2 --> Res
```

---

## 4. 実装参照

- 鍵導出および復号エンジンの完全な実装は [`tools/recpx/recpx.cpp`](../tools/recpx/recpx.cpp) を参照してください。
- 後段の B25 デスクランブル（`--b25` オプション）では、`libaribb25`（`multi2_round=4`, `emm_proc=0`, `unit_size=188`）を用いて DES 復号直後の 188 バイト TS パケットをそのままオンザフライ復号します。
