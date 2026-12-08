// SPDX-License-Identifier: MIT
/*
 * PX-S3U Standalone Recording CLI (recpx)
 * 
 * Standalone userspace ISDB-T/S recording tool for PLEX PX-S3U.
 * Completely eliminates kernel module (DKMS) dependency by using libusb-1.0
 * and real-time DES decryption (Transport Transform V7).
 */

#include <iostream>
#include <iomanip>
#include <vector>
#include <array>
#include <string>
#include <chrono>
#include <thread>
#include <cstring>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <unistd.h>
#include <fcntl.h>

#include <libusb-1.0/libusb.h>
#include <openssl/des.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <queue>
#include <getopt.h>

#ifdef USE_B25
#include <aribb25/arib_std_b25.h>
#include <aribb25/b_cas_card.h>
#endif

namespace {

constexpr uint16_t USB_VID_PLEX = 0x0b06;
constexpr uint16_t USB_PID_S3U  = 0x0001;

constexpr uint8_t EP_BULK_IN = 0x81; // Pipe 0 for Single Receiver PX-S3U (EP 0x81)
constexpr uint8_t DEMOD_SLAVE_TER = 0x30; // Toshiba TC90512 ISDB-T on PX-S3U
constexpr uint8_t DEMOD_SLAVE_SAT = 0x32; // Toshiba TC90512 ISDB-S on PX-S3U
constexpr size_t TS_PACKET_SIZE = 188;
constexpr size_t TS_PAYLOAD_SIZE = 184;
constexpr size_t NUM_URBS = 128; // Official driver uses 0x80 (128) URBs
constexpr size_t URB_BUFFER_SIZE = 96256; // 512 TS packets per URB (Hardware FIFO block)
constexpr size_t RING_SLOTS = 256; // Ring buffer slots for async processing

volatile sig_atomic_t g_running = 1;

void signal_handler(int sig) {
    (void)sig;
    g_running = 0;
}

// ============================================================================
// AS11 USB Control Protocol
// ============================================================================

enum class As11Request : uint8_t {
    ReadIr                  = 0x00,
    SetIrMode               = 0x01,
    I2cRead                 = 0x02,
    I2cWrite                = 0x03,
    ChannelFilterRead       = 0x04,
    ChannelFilterWrite      = 0x05,
    DscStart                = 0x06,
    DscStop                 = 0x07,
    Gpio                    = 0x08,
    ResetChannel            = 0x09,
    GetHighSpeed            = 0x0a,
    CustomerInfo            = 0x0c,
    I2cBufferFill           = 0x0d,
    I2cBufferSend           = 0x0e,
    GpioRead                = 0x0f,
    GpioExSet               = 0x10,
    GpioExGet               = 0x11,
    ResetEncryptionChip     = 0x12,
    WriteEncryptionRegister = 0x13,
    I2cWriteNoStop          = 0x14,
    SysCtrlRead             = 0x17,
    SysCtrlWrite            = 0x18,
    I2cReadNoWait           = 0x19,
    GetDeviceRandomKey      = 0x1a,
};

bool usb_control(libusb_device_handle* dev, uint8_t req_type, uint8_t req,
                 uint16_t val, uint16_t idx, unsigned char* data, uint16_t len,
                 unsigned int timeout_ms = 1000)
{
    int ret = libusb_control_transfer(dev, req_type, req, val, idx, data, len, timeout_ms);
    return ret >= 0;
}

bool as11_gpio(libusb_device_handle* dev, uint8_t val, uint8_t mask, unsigned delay_ms = 0)
{
    uint16_t v = (static_cast<uint16_t>(mask) << 8) | val;
    unsigned char resp[1] = {0};
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::Gpio),
                                      v, 0, resp, 1, 1000);
    bool ok = (ret == 1);
    if (!ok) {
        std::cerr << "[recpx] Warning: as11_gpio(val=0x" << std::hex << (int)val
                  << ", mask=0x" << (int)mask << std::dec << ") failed (ret=" << ret << ")" << std::endl;
    }
    if (delay_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
    return ok;
}

bool as11_i2c_write(libusb_device_handle* dev, uint8_t slave, uint8_t reg, const uint8_t* data, uint8_t len)
{
    uint8_t current_reg = reg;
    for (size_t offset = 0; offset < len; ) {
        size_t chunk = (len - offset >= 2) ? 2 : 1;
        uint16_t val = (static_cast<uint16_t>(current_reg) << 8) | slave;
        uint16_t idx = data[offset];
        if (chunk > 1) {
            idx |= (static_cast<uint16_t>(data[offset + 1]) << 8);
        }
        std::vector<unsigned char> resp(chunk + 1, 0);
        int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::I2cWrite),
                                          val, idx, resp.data(), chunk + 1, 1000);
        if (ret != static_cast<int>(chunk + 1) || resp[0] != 1) {
            return false;
        }
        offset += chunk;
        current_reg = static_cast<uint8_t>(current_reg + chunk);
    }
    return true;
}

bool as11_i2c_write_byte(libusb_device_handle* dev, uint8_t addr, uint8_t reg, uint8_t val)
{
    return as11_i2c_write(dev, addr, reg, &val, 1);
}

bool as11_i2c_read(libusb_device_handle* dev, uint8_t addr, uint8_t reg, uint8_t* data, uint8_t len)
{
    uint16_t v = (static_cast<uint16_t>(reg) << 8) | addr;
    std::vector<unsigned char> resp(len + 1, 0);
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::I2cRead),
                                      v, 0, resp.data(), len + 1, 1000);
    if (ret != len + 1 || resp[0] != 1) {
        return false;
    }
    std::memcpy(data, resp.data() + 1, len);
    return true;
}

bool as11_i2c_buffer_fill(libusb_device_handle* dev, uint8_t staging_offset, const uint8_t* data, uint8_t size)
{
    if (!data || size == 0 || size > 3) return false;
    uint8_t d0 = data[0];
    uint8_t d1 = (size > 1) ? data[1] : 0;
    uint8_t d2 = (size > 2) ? data[2] : 0;
    uint16_t val = (static_cast<uint16_t>(d0) << 8) | staging_offset;
    uint16_t idx = (static_cast<uint16_t>(d2) << 8) | d1;

    std::vector<unsigned char> resp(size + 1, 0);
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::I2cBufferFill),
                                      val, idx, resp.data(), size + 1, 1000);
    return ret == size + 1 && resp[0] == 1;
}

bool as11_i2c_buffer_send(libusb_device_handle* dev, uint8_t slave, uint8_t staged_len, bool stop = false)
{
    uint16_t val = (static_cast<uint16_t>(stop ? 1 : 0) << 8) | slave;
    std::vector<unsigned char> resp(staged_len + 1, 0);
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::I2cBufferSend),
                                      val, 0, resp.data(), staged_len + 1, 1000);
    if (ret != staged_len + 1 || resp[0] != 1) {
        std::cerr << "[recpx] as11_i2c_buffer_send error: ret=" << ret << " expected=" << (int)(staged_len + 1)
                  << " resp[0]=" << (ret > 0 ? (int)resp[0] : -1) << std::endl;
        return false;
    }
    return true;
}

bool tuner_bridge_write(libusb_device_handle* dev, uint8_t demod_slave, uint8_t reg, uint8_t value)
{
    // Write {0xfe, 0xc6, reg, value} via AS11 I2C buffer
    uint8_t chunk1[3] = {0xfe, 0xc6, reg};
    if (!as11_i2c_buffer_fill(dev, 0, chunk1, 3)) {
        std::cerr << "[recpx] tuner_bridge_write: fill1 failed (reg=0x" << std::hex << (int)reg << std::dec << ")" << std::endl;
        return false;
    }
    uint8_t chunk2[1] = {value};
    if (!as11_i2c_buffer_fill(dev, 3, chunk2, 1)) {
        std::cerr << "[recpx] tuner_bridge_write: fill2 failed (reg=0x" << std::hex << (int)reg << std::dec << ")" << std::endl;
        return false;
    }
    if (!as11_i2c_buffer_send(dev, demod_slave, 4, false)) {
        std::cerr << "[recpx] tuner_bridge_write: send failed (slave=0x" << std::hex << (int)demod_slave
                  << " reg=0x" << (int)reg << std::dec << ")" << std::endl;
        return false;
    }
    return true;
}

bool tuner_bridge_read(libusb_device_handle* dev, uint8_t demod_slave, uint8_t reg, uint8_t* val_out)
{
    if (!val_out) return false;
    // Step 1: Arm bridge with {0xc6, reg} at 0xfe
    uint8_t arm_data[2] = {0xc6, reg};
    if (!as11_i2c_write(dev, demod_slave, 0xfe, arm_data, 2)) {
        std::cerr << "[recpx] tuner_bridge_read: arm failed (reg=0x" << std::hex << (int)reg << std::dec << ")" << std::endl;
        return false;
    }

    // Step 2: Trigger bridge read with {0xc7} using I2cWriteNoStop (0x14)
    uint16_t v = (static_cast<uint16_t>(0xfe) << 8) | demod_slave;
    uint16_t idx = 0xc7;
    unsigned char resp[2] = {0};
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::I2cWriteNoStop),
                                      v, idx, resp, 2, 1000);
    if (ret != 2 || resp[0] != 1) {
        std::cerr << "[recpx] tuner_bridge_read: trigger failed (ret=" << ret << " resp[0]=" << (int)resp[0] << ")" << std::endl;
        return false;
    }

    // Step 3: Read result using I2cReadNoWait (0x19)
    unsigned char read_resp[2] = {0};
    ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::I2cReadNoWait),
                                  demod_slave, 0, read_resp, 2, 1000);
    if (ret != 2 || read_resp[0] != 1) {
        std::cerr << "[recpx] tuner_bridge_read: read failed (ret=" << ret << " resp[0]=" << (int)read_resp[0] << ")" << std::endl;
        return false;
    }

    *val_out = read_resp[1];
    return true;
}

bool tuner_bridge_mask(libusb_device_handle* dev, uint8_t demod_slave, uint8_t reg, uint8_t and_mask, uint8_t or_mask)
{
    uint8_t val = 0;
    if (!tuner_bridge_read(dev, demod_slave, reg, &val)) return false;
    val = (val & and_mask) | or_mask;
    return tuner_bridge_write(dev, demod_slave, reg, val);
}

bool sat_tuner_write_bytes(libusb_device_handle* dev, const uint8_t* data, uint8_t len)
{
    // Write {0xfe, data[0..len-1]} via AS11 I2C buffer to DEMOD_SLAVE_SAT
    std::vector<uint8_t> buf;
    buf.reserve(len + 1);
    buf.push_back(0xfe);
    buf.insert(buf.end(), data, data + len);

    size_t total = buf.size();
    for (size_t offset = 0; offset < total; ) {
        size_t chunk_size = std::min(total - offset, static_cast<size_t>(3));
        if (!as11_i2c_buffer_fill(dev, static_cast<uint8_t>(offset), buf.data() + offset, static_cast<uint8_t>(chunk_size))) {
            std::cerr << "[recpx] sat_tuner_write_bytes fill failed at offset " << offset << std::endl;
            return false;
        }
        offset += chunk_size;
    }
    if (!as11_i2c_buffer_send(dev, DEMOD_SLAVE_SAT, static_cast<uint8_t>(total), false)) {
        std::cerr << "[recpx] sat_tuner_write_bytes send failed" << std::endl;
        return false;
    }
    return true;
}

bool as11_cf_write(libusb_device_handle* dev, uint8_t reg, const uint8_t* data, uint8_t len, uint8_t local = 0)
{
    if (len == 0 || len > 3) return false;
    uint8_t effective = (local == 1) ? (reg | 0x80) : reg;
    uint8_t d0 = data[0];
    uint8_t d1 = (len > 1) ? data[1] : 0;
    uint8_t d2 = (len > 2) ? data[2] : 0;
    uint16_t val = (static_cast<uint16_t>(d0) << 8) | effective;
    uint16_t idx = (static_cast<uint16_t>(d2) << 8) | d1;

    std::vector<unsigned char> resp(len + 1, 0);
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::ChannelFilterWrite),
                                      val, idx, resp.data(), len + 1, 1000);
    return ret == len + 1;
}

bool as11_cf_write_byte(libusb_device_handle* dev, uint8_t reg, uint8_t val, uint8_t local = 0)
{
    return as11_cf_write(dev, reg, &val, 1, local);
}

bool as11_start_dsc(libusb_device_handle* dev, uint8_t local_lane = 0)
{
    unsigned char resp[1] = {0};
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::DscStart),
                                      local_lane, 0, resp, 1, 1000);
    return ret == 1 && resp[0] == 1;
}

bool as11_stop_dsc(libusb_device_handle* dev, uint8_t local_lane = 0)
{
    unsigned char resp[1] = {0};
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::DscStop),
                                      local_lane, 0, resp, 1, 1000);
    return ret == 1 && resp[0] == 1;
}

bool as11_get_random_seed(libusb_device_handle* dev, uint8_t* seed_out16)
{
    return usb_control(dev, 0xc0, static_cast<uint8_t>(As11Request::GetDeviceRandomKey), 0, 0, seed_out16, 16);
}

// ============================================================================
// Transport Transform V7 (DES Decryption Key Derivation & Packet Processing)
// ============================================================================

struct TransportMaterialV7 {
    std::array<uint8_t, 8> first_des_key{};
    std::array<uint8_t, 8> second_des_key{};
    std::array<uint8_t, 4> xor_state{};
};

constexpr uint8_t kKt1Mask[14] = {0x60, 0x57, 0x79, 0x88, 0,    0x00, 0x02,
                                  0x6f, 0x67, 0x40, 0,    0x00, 0xfa, 0xcd};
constexpr uint8_t kKt2Permutation[14] = {11, 2, 1, 13, 4, 7, 6, 5, 0, 10, 3, 12, 9, 8};

bool derive_transport_material_v7(const uint8_t* link_seed, TransportMaterialV7* out)
{
    if (!link_seed || !out) return false;

    std::array<uint8_t, 112> bits{};
    for (size_t i = 0; i < 16; ++i) {
        for (size_t bit = 0; bit < 7; ++bit) {
            bits[i * 7 + bit] = static_cast<uint8_t>((link_seed[i] >> (bit + 1)) & 1U);
        }
    }

    std::array<uint8_t, 14> packed{};
    for (size_t i = 0; i < 7; ++i) {
        for (size_t bit = 0; bit < 8; ++bit) {
            packed[7 + i] |= static_cast<uint8_t>(bits[i * 8 + bit] << bit);
            packed[i]     |= static_cast<uint8_t>(bits[56 + i * 8 + bit] << bit);
        }
    }

    uint8_t low_bits_a = 0;
    uint8_t low_bits_z = 0;
    for (size_t i = 0; i < 8; ++i) {
        low_bits_a |= static_cast<uint8_t>((link_seed[i] & 1U) << i);
        low_bits_z |= static_cast<uint8_t>((link_seed[8 + i] & 1U) << i);
    }

    std::array<uint8_t, 14> mixed{};
    for (size_t i = 0; i < mixed.size(); ++i) {
        const uint8_t mask = (i == 4) ? low_bits_a : ((i == 10) ? low_bits_z : kKt1Mask[i]);
        mixed[i] = static_cast<uint8_t>(packed[i] ^ mask);
    }

    std::array<uint8_t, 14> kt1{};
    for (size_t i = 0; i < kt1.size(); ++i) {
        kt1[i] = static_cast<uint8_t>((mixed[(i + 6) % 14] >> 3U) | (mixed[(i + 7) % 14] << 5U));
    }

    std::array<uint8_t, 14> kt2_mask = {
        low_bits_z, low_bits_a, low_bits_a, low_bits_z, 0xcf,       low_bits_z, 0x02,
        low_bits_a, low_bits_z, low_bits_z, low_bits_a, low_bits_z, low_bits_a, low_bits_z
    };
    std::array<uint8_t, 14> transformed{};
    for (size_t i = 0; i < transformed.size(); ++i) {
        transformed[i] = static_cast<uint8_t>(kt1[kKt2Permutation[i]] ^ kt2_mask[i]);
    }

    out->xor_state[0] = static_cast<uint8_t>((transformed[8] << 4U) | (transformed[9] >> 4U));
    out->xor_state[1] = static_cast<uint8_t>((transformed[9] << 4U) | (transformed[12] >> 4U));
    out->xor_state[2] = static_cast<uint8_t>((transformed[1] & 0xf0U) | (transformed[3] >> 4U));
    out->xor_state[3] = static_cast<uint8_t>((transformed[6] & 0xf0U) | (transformed[0] & 0x0fU));

    std::array<uint8_t, 112> key_bits{};
    for (size_t i = 0; i < transformed.size(); ++i) {
        for (size_t bit = 0; bit < 8; ++bit) {
            key_bits[i * 8 + bit] = static_cast<uint8_t>((transformed[i] >> bit) & 1U);
        }
    }
    for (size_t bit = 0; bit < 56; ++bit) {
        out->first_des_key[7 - bit / 7]  |= static_cast<uint8_t>(key_bits[bit] << (bit % 7 + 1));
        out->second_des_key[7 - bit / 7] |= static_cast<uint8_t>(key_bits[56 + bit] << (bit % 7 + 1));
    }
    return true;
}

class DesDecryptor {
public:
    bool init(const TransportMaterialV7& mat) {
        DES_cblock k1;
        DES_cblock k2;
        std::memcpy(k1, mat.first_des_key.data(), 8);
        std::memcpy(k2, mat.second_des_key.data(), 8);
        DES_set_key_unchecked(&k1, &ks1_);
        DES_set_key_unchecked(&k2, &ks2_);
        xor_state_ = mat.xor_state;
        valid_ = true;
        return true;
    }

    void decrypt_packet(const uint8_t* in188, uint8_t* out188) const {
        if (!valid_) {
            std::memcpy(out188, in188, 188);
            return;
        }

        // Header: first 4 bytes pass through in clear
        out188[0] = 0x47; // ensure sync byte
        out188[1] = in188[1];
        out188[2] = in188[2];
        out188[3] = in188[3];

        // 8-byte periodic XOR index pattern from _Z12DTV_DecrypTSP13_STnimControlPhS1_
        static constexpr uint8_t kXorPattern[8] = {0, 0, 3, 1, 0, 2, 1, 2};

        // Payload: 184 bytes (23 blocks of 8 bytes)
        // Step 1: 8-byte periodic XOR mapping
        std::array<uint8_t, 184> xored;
        for (size_t i = 0; i < 184; ++i) {
            xored[i] = in188[4 + i] ^ xor_state_[kXorPattern[i % 8]];
        }

        // Step 2: DES-ECB decryption
        // Block 0..15 (16 blocks = 128 bytes): Key 1 (ks1_)
        // Block 16..22 (7 blocks = 56 bytes): Key 2 (ks2_)
        for (size_t b = 0; b < 23; ++b) {
            DES_cblock in_blk;
            DES_cblock out_blk;
            std::memcpy(in_blk, &xored[b * 8], 8);
            const DES_key_schedule* ks = (b < 16) ? &ks1_ : &ks2_;
            DES_ecb_encrypt(&in_blk, &out_blk, const_cast<DES_key_schedule*>(ks), DES_DECRYPT);
            std::memcpy(&out188[4 + b * 8], out_blk, 8);
        }
    }

private:
    bool valid_{false};
    DES_key_schedule ks1_{};
    DES_key_schedule ks2_{};
    std::array<uint8_t, 4> xor_state_{};
};

// ============================================================================
// PX-S3U Hardware Initialization & Tuning
// ============================================================================

bool power_up_s3u(libusb_device_handle* dev, int lnb_mode = 1)
{
    std::cerr << "[recpx] Performing PX-S3U hardware power-up sequence..." << std::endl;
    // Tuner Power ON (Active Low on GPIO 0x08)
    as11_gpio(dev, 0x00, 0x08, 10);
    as11_gpio(dev, 0x44, 0x44, 10);
    as11_gpio(dev, 0x00, 0x44, 10);
    as11_gpio(dev, 0x44, 0x44, 10);

    // LNB 15V Control on GPIO 0x20
    if (lnb_mode) {
        std::cerr << "[recpx] LNB Power: 15V ON (GPIO 0x20)" << std::endl;
        as11_gpio(dev, 0x00, 0x20, 10);
        as11_gpio(dev, 0x20, 0x20, 10);
    } else {
        std::cerr << "[recpx] LNB Power: OFF (GPIO 0x20)" << std::endl;
        as11_gpio(dev, 0x00, 0x20, 10);
    }

    // ASIE5606 Reset pulse on 0x11
    as11_gpio(dev, 0x11, 0x11, 5);
    as11_gpio(dev, 0x00, 0x11, 5);
    as11_gpio(dev, 0x11, 0x11, 10);

    // ASIE5606 Reset pulse on 0x80
    as11_gpio(dev, 0x80, 0x80, 5);
    as11_gpio(dev, 0x00, 0x80, 5);
    as11_gpio(dev, 0x80, 0x80, 10);

    return true;
}

bool check_and_init_asie5606(libusb_device_handle* dev)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    uint8_t rev_resp[1] = {0};
    if (!as11_i2c_read(dev, 0x4a, 0x09, rev_resp, 1)) {
        std::cerr << "[recpx] Warning: ASIE5606 I2C read 0x4a reg 0x09 failed" << std::endl;
        return false;
    }
    uint8_t raw = rev_resp[0];
    uint8_t decoded = (raw & 0x3e) >> 1;
    std::cerr << "[recpx] ASIE5606 Chip ID: raw=0x" << std::hex << (int)raw
              << " decoded=0x" << (int)decoded << std::dec << std::endl;

    if (decoded != 0x03 && decoded != 0x0f && decoded != 0x10) {
        std::cerr << "[recpx] Error: Unsupported ASIE5606 revision decoded=0x" << std::hex << (int)decoded << std::endl;
        return false;
    }

    // Verify controller 0x05 is idle (0x00)
    uint8_t c05 = 0;
    if (as11_i2c_read(dev, 0x4a, 0x05, &c05, 1)) {
        std::cerr << "[recpx] ASIE5606 initial reg 0x05: 0x" << std::hex << (int)c05 << std::dec << std::endl;
    }

    return true;
}

// ============================================================================
// Frontend & Tuner Initialization Tables & Algorithms
// ============================================================================

struct RegisterValue {
    uint8_t reg;
    uint8_t val;
};

// S3U Satellite Demod (0x32) Init Table (42 entries)
constexpr RegisterValue kSatelliteDemodInit[] = {
    {0x01, 0x90}, {0x03, 0x00}, {0x04, 0x02}, {0x06, 0x00}, {0x07, 0x41}, {0x08, 0x00},
    {0x09, 0x00}, {0x0a, 0xff}, {0x0c, 0x59}, {0x0d, 0xf2}, {0x0e, 0xf0}, {0x0f, 0x50},
    {0x10, 0xb2}, {0x11, 0x00}, {0x12, 0x30}, {0x13, 0x80}, {0x14, 0x00}, {0x15, 0x00},
    {0x17, 0x00}, {0x1a, 0x00}, {0x1b, 0x00}, {0x1c, 0x00}, {0x1d, 0x00}, {0x1e, 0x00},
    {0x1f, 0x00}, {0x20, 0x00}, {0x38, 0x40}, {0x39, 0x10}, {0x3b, 0x90}, {0x51, 0xb0},
    {0x52, 0x89}, {0x53, 0xb3}, {0x5a, 0x2d}, {0x5b, 0xd3}, {0x85, 0x69}, {0x87, 0x04},
    {0x8d, 0x00}, {0x8e, 0x00}, {0xa3, 0x11}, {0xa4, 0x00}, {0xa5, 0x40}, {0xa6, 0x04},
};

// S3U Official Satellite Frequency Configuration (24 entries: BS1..BS23, CS2..CS24)
struct SatFreqConfig {
    const char* name;
    uint32_t freq_khz;
    uint8_t pkt1[4]; // bytes written in packet 1 (after 0xc0)
    uint8_t pkt2;    // byte written in packet 2 (after 0xc0)
    uint8_t pkt3[2]; // bytes written in packet 3 (after 0xc0)
    uint8_t pkt4;    // byte written in packet 4 (after 0xc0)
};

constexpr SatFreqConfig kSatFreqConfigs[24] = {
    {"BS01", 11727480, {0x28, 0x29, 0xe0, 0xd2}, 0xe4, {0xf4, 0xd6}, 0x48},
    {"BS03", 11765840, {0x24, 0x40, 0xe0, 0xe2}, 0xe4, {0xf4, 0xe6}, 0x44},
    {"BS05", 11804200, {0x24, 0x66, 0xe0, 0xe2}, 0xe4, {0xf4, 0xe6}, 0x44},
    {"BS07", 11842560, {0x24, 0x8d, 0xe0, 0x20}, 0xe4, {0xf4, 0x24}, 0x44},
    {"BS09", 11880920, {0x24, 0xb3, 0xe0, 0x20}, 0xe4, {0xf4, 0x24}, 0x44},
    {"BS11", 11919280, {0x24, 0xd9, 0xe0, 0x20}, 0xe4, {0xf4, 0x24}, 0x44},
    {"BS13", 11957640, {0x25, 0x00, 0xe0, 0x20}, 0xe4, {0xf4, 0x24}, 0x45},
    {"BS15", 11996000, {0x25, 0x26, 0xe0, 0x40}, 0xe4, {0xf4, 0x44}, 0x45},
    {"BS17", 12034360, {0x25, 0x4c, 0xe0, 0x40}, 0xe4, {0xf4, 0x44}, 0x45},
    {"BS19", 12072720, {0x25, 0x73, 0xe0, 0x40}, 0xe4, {0xf4, 0x44}, 0x45},
    {"BS21", 12111080, {0x25, 0x99, 0xe0, 0x40}, 0xe4, {0xf4, 0x44}, 0x45},
    {"BS23", 12149440, {0x25, 0xbf, 0xe0, 0x60}, 0xe4, {0xf4, 0x64}, 0x45},
    {"CS02", 12291000, {0x26, 0x4d, 0xe0, 0x60}, 0xe4, {0xf4, 0x64}, 0x46},
    {"CS04", 12331000, {0x26, 0x75, 0xe0, 0x80}, 0xe4, {0xf4, 0x84}, 0x46},
    {"CS06", 12371000, {0x26, 0x9d, 0xe0, 0x80}, 0xe4, {0xf4, 0x84}, 0x46},
    {"CS08", 12411000, {0x26, 0xc5, 0xe0, 0x80}, 0xe4, {0xf4, 0x84}, 0x46},
    {"CS10", 12451000, {0x26, 0xed, 0xe0, 0x80}, 0xe4, {0xf4, 0x84}, 0x46},
    {"CS12", 12491000, {0x27, 0x15, 0xe0, 0xa0}, 0xe4, {0xf4, 0xa4}, 0x47},
    {"CS14", 12531000, {0x27, 0x3d, 0xe0, 0xa0}, 0xe4, {0xf4, 0xa4}, 0x47},
    {"CS16", 12571000, {0x27, 0x65, 0xe0, 0xa0}, 0xe4, {0xf4, 0xa4}, 0x47},
    {"CS18", 12611000, {0x27, 0x8d, 0xe0, 0xa0}, 0xe4, {0xf4, 0xa4}, 0x47},
    {"CS20", 12651000, {0x27, 0xb5, 0xe0, 0xc0}, 0xe4, {0xf4, 0xc4}, 0x47},
    {"CS22", 12691000, {0x27, 0xdd, 0xe0, 0xc0}, 0xe4, {0xf4, 0xc4}, 0x47},
    {"CS24", 12731000, {0x28, 0x05, 0xe0, 0xc0}, 0xe4, {0xf4, 0xc4}, 0x48},
};

// S3U Terrestrial Demod (0x30) Init Table (13 entries)
constexpr RegisterValue kTerrestrialDemodInit[] = {
    {0x47, 0x00}, {0x75, 0x02}, {0xb0, 0xa0}, {0xb2, 0x3d}, {0xb3, 0x25},
    {0xb4, 0x8b}, {0xb5, 0x4b}, {0xb6, 0x3f}, {0xb7, 0xff}, {0xb8, 0xff},
    {0x22, 0x8f}, {0x5f, 0x80}, {0xef, 0x01},
};

// FC0012 Tuner Init Table (21 entries)
constexpr RegisterValue kFc0012Init[] = {
    {0x01, 0x05}, {0x02, 0x10}, {0x03, 0x00}, {0x04, 0x00}, {0x05, 0x0f}, {0x06, 0x00},
    {0x07, 0x00}, {0x08, 0xff}, {0x09, 0x6e}, {0x0a, 0xb8}, {0x0b, 0x82}, {0x0c, 0xf8},
    {0x0d, 0x02}, {0x0e, 0x00}, {0x0f, 0x00}, {0x10, 0x00}, {0x11, 0x00}, {0x12, 0x1b},
    {0x13, 0x10}, {0x14, 0x00}, {0x15, 0x04},
};

struct Fc0012Pll {
    uint8_t reg1{0};
    uint8_t reg2{0};
    uint8_t reg3{0};
    uint8_t reg4{0};
    uint8_t reg5{0};
    uint8_t reg6{0};
    bool vco_select{false};
    bool valid{false};
};

Fc0012Pll compute_fc0012_pll(uint32_t freq_khz)
{
    Fc0012Pll pll{};
    if (freq_khz == 0) return pll;

    struct Band {
        uint32_t multi;
        uint8_t reg5;
        uint8_t reg6;
    };
    static const Band kBands[] = {
        {96, 0x82, 0x00}, {64, 0x82, 0x02}, {48, 0x42, 0x00}, {32, 0x42, 0x02}, {24, 0x22, 0x00},
        {16, 0x22, 0x02}, {12, 0x12, 0x00}, {8, 0x12, 0x02},  {6, 0x0a, 0x00},  {4, 0x0a, 0x02},
    };

    uint32_t multi = 0;
    uint8_t reg5 = 0;
    uint8_t reg6 = 0;
    constexpr uint32_t kFc0012BandProductLimit = 0x36523fU; // 3559999
    for (const auto& band : kBands) {
        uint64_t product = static_cast<uint64_t>(freq_khz) * band.multi;
        if (product <= kFc0012BandProductLimit) {
            multi = band.multi;
            reg5 = band.reg5;
            reg6 = band.reg6;
            break;
        }
    }
    if (multi == 0) return pll;

    uint64_t f_vco = static_cast<uint64_t>(freq_khz) * multi;
    constexpr uint32_t kFc0012VcoSelectMinKhz = 3060000U;
    constexpr uint16_t kFc0012XtalKhz2 = 18000U;

    bool vco_select = false;
    if (f_vco >= kFc0012VcoSelectMinKhz) {
        reg6 |= 0x08U;
        vco_select = true;
    }

    uint16_t xdiv = static_cast<uint16_t>(f_vco / kFc0012XtalKhz2);
    if ((f_vco - static_cast<uint64_t>(xdiv) * kFc0012XtalKhz2) >= (kFc0012XtalKhz2 / 2U)) {
        xdiv += 1;
    }

    uint8_t pm = static_cast<uint8_t>(xdiv / 8U);
    uint8_t am = static_cast<uint8_t>(xdiv - 8U * pm);
    uint8_t reg1 = 0, reg2 = 0;
    if (am < 2U) {
        reg1 = static_cast<uint8_t>(am + 8U);
        reg2 = static_cast<uint8_t>(pm - 1U);
    } else {
        reg1 = am;
        reg2 = pm;
    }

    uint64_t remainder = f_vco - (f_vco / kFc0012XtalKhz2) * kFc0012XtalKhz2;
    uint16_t xin = static_cast<uint16_t>((remainder << 15U) / kFc0012XtalKhz2);
    if (xin >= 16384U) {
        xin += 32768U;
    }
    uint8_t reg3 = static_cast<uint8_t>(xin >> 8U);
    uint8_t reg4 = static_cast<uint8_t>(xin & 0xffU);

    // 6 MHz bandwidth bit7 and reg5 bits
    reg6 |= 0x80U;
    reg5 |= 0x07U;

    pll.reg1 = reg1;
    pll.reg2 = reg2;
    pll.reg3 = reg3;
    pll.reg4 = reg4;
    pll.reg5 = reg5;
    pll.reg6 = reg6;
    pll.vco_select = vco_select;
    pll.valid = true;
    return pll;
}

uint32_t terrestrial_tune_center_khz(uint32_t freq_khz)
{
    if (freq_khz == 0) return 0;
    uint64_t truncated = static_cast<uint64_t>(freq_khz / 1000U) * 1000U;
    if (truncated >= 165000U && truncated <= 167000U) return 167143U;
    if (truncated >= 195000U && truncated <= 197000U) return 195143U;
    if (truncated >= 471000U && truncated <= 473000U) return 473143U;
    return static_cast<uint32_t>(truncated + 143U);
}

bool calibrate_fc0012_vco(libusb_device_handle* dev, uint8_t demod_slave, uint8_t reg6, bool vco_select)
{
    tuner_bridge_write(dev, demod_slave, 0x0e, 0x80);
    tuner_bridge_write(dev, demod_slave, 0x0e, 0x00);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    tuner_bridge_write(dev, demod_slave, 0x0e, 0x00);

    uint8_t tmp = 0;
    if (!tuner_bridge_read(dev, demod_slave, 0x0e, &tmp)) return false;
    tmp &= 0x3f;

    if (vco_select) {
        if (tmp > 0x3c) {
            reg6 &= ~0x08U;
            tuner_bridge_write(dev, demod_slave, 0x06, reg6);
            tuner_bridge_write(dev, demod_slave, 0x0e, 0x80);
            tuner_bridge_write(dev, demod_slave, 0x0e, 0x00);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    } else if (tmp < 0x02) {
        reg6 |= 0x08U;
        tuner_bridge_write(dev, demod_slave, 0x06, reg6);
        tuner_bridge_write(dev, demod_slave, 0x0e, 0x80);
        tuner_bridge_write(dev, demod_slave, 0x0e, 0x00);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

bool adjust_fc0012_gain(libusb_device_handle* dev, uint8_t demod_slave)
{
    tuner_bridge_write(dev, demod_slave, 0x12, 0x00);
    uint8_t r12 = 0, r13 = 0, r0d = 0, r10 = 0;
    if (!tuner_bridge_read(dev, demod_slave, 0x12, &r12)) return false;
    if (!tuner_bridge_read(dev, demod_slave, 0x13, &r13)) return false;
    r13 &= 0x1f;
    if (!tuner_bridge_read(dev, demod_slave, 0x0d, &r0d)) return false;
    if ((r0d & 0x10) == 0) {
        tuner_bridge_write(dev, demod_slave, 0x10, 0x00);
    }
    if (!tuner_bridge_read(dev, demod_slave, 0x10, &r10)) return false;

    constexpr uint8_t kGainTable[8] = {10, 8, 6, 4, 2, 0, 0, 0};
    unsigned gain = static_cast<unsigned>(r12 & 0x1f) * 2 + kGainTable[(r12 >> 5) & 0x07];

    auto set_r13 = [&](uint8_t final_r13) {
        uint8_t d = 0;
        tuner_bridge_read(dev, demod_slave, 0x0d, &d);
        tuner_bridge_write(dev, demod_slave, 0x0d, d & 0xef);
        tuner_bridge_write(dev, demod_slave, 0x13, final_r13);
    };

    auto adjust = [&](uint8_t final_r13) {
        uint8_t d = 0, c10 = 0;
        tuner_bridge_read(dev, demod_slave, 0x0d, &d);
        tuner_bridge_write(dev, demod_slave, 0x0d, d & 0xef);
        tuner_bridge_write(dev, demod_slave, 0x10, 0x00);
        tuner_bridge_read(dev, demod_slave, 0x10, &c10);
        tuner_bridge_read(dev, demod_slave, 0x0d, &d);
        tuner_bridge_write(dev, demod_slave, 0x0d, d | 0x10);
        tuner_bridge_write(dev, demod_slave, 0x10, static_cast<uint8_t>(c10 - 3));
        tuner_bridge_write(dev, demod_slave, 0x13, final_r13);
    };

    if (r13 == 0x0a) {
        if (gain > 56) set_r13(0x14);
        else if (gain < 32) adjust(0x02);
    } else if (r13 == 0x02) {
        if (gain > 54) adjust(0x0a);
    } else if (r13 == 0x14) {
        if (gain > 54) set_r13(0x10);
        else if (gain < 42) adjust(0x0a);
    } else if (r13 == 0x10) {
        if (gain < 52) set_r13(0x14);
    } else {
        set_r13(0x10);
    }
    return true;
}

bool init_demod_and_tuner_hardware(libusb_device_handle* dev)
{
    std::cerr << "[recpx] Initializing Satellite Demodulator (0x32)..." << std::endl;
    for (const auto& kv : kSatelliteDemodInit) {
        as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, kv.reg, kv.val);
    }

    std::cerr << "[recpx] Initializing Terrestrial Demodulator (" << std::hex << (int)DEMOD_SLAVE_TER << std::dec << ")..." << std::endl;
    for (const auto& kv : kTerrestrialDemodInit) {
        as11_i2c_write_byte(dev, DEMOD_SLAVE_TER, kv.reg, kv.val);
    }

    std::cerr << "[recpx] Initializing FC0012 Tuner via I2C bridge (slave 0x" << std::hex << (int)DEMOD_SLAVE_TER << std::dec << ")..." << std::endl;
    for (const auto& kv : kFc0012Init) {
        tuner_bridge_write(dev, DEMOD_SLAVE_TER, kv.reg, kv.val);
    }

    return true;
}

bool init_tc90512_terrestrial(libusb_device_handle* dev, int channel)
{
    std::cerr << "[recpx] Tuning TC90512 & FC0012 for ISDB-T channel " << channel << "..." << std::endl;

    uint32_t freq_khz = 473143 + (channel - 13) * 6000;
    uint32_t center_khz = terrestrial_tune_center_khz(freq_khz);
    std::cerr << "[recpx] Center Frequency: " << std::dec << center_khz << " kHz" << std::endl;

    // ★ UHF Band Selector on SAT demodulator (0x32 reg 0x14)
    if (center_khz >= 255144 && center_khz <= 767142) {
        as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x14, 0x20);
    } else {
        as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x14, 0x00);
    }

    // Mute SAT TS output to prevent bus collision
    as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x1c, 0x80);
    as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x1f, 0x22);

    // TER TS Output pin enable (reg 0x1d = 0x00)
    as11_i2c_write_byte(dev, DEMOD_SLAVE_TER, 0x1d, 0x00);

    // Acquisition prefix
    as11_i2c_write_byte(dev, DEMOD_SLAVE_TER, 0x25, 0x00);
    as11_i2c_write_byte(dev, DEMOD_SLAVE_TER, 0x23, 0x4d);

    // FC0012 PLL calculation
    Fc0012Pll pll = compute_fc0012_pll(center_khz);
    if (!pll.valid) {
        std::cerr << "[recpx] Error: Invalid PLL for frequency " << center_khz << " kHz" << std::endl;
        return false;
    }

    // RSSI Calibration
    tuner_bridge_mask(dev, DEMOD_SLAVE_TER, 0x09, 0xff, 0x10);
    tuner_bridge_mask(dev, DEMOD_SLAVE_TER, 0x06, 0xff, 0x01);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    tuner_bridge_mask(dev, DEMOD_SLAVE_TER, 0x09, 0xef, 0x00);
    tuner_bridge_mask(dev, DEMOD_SLAVE_TER, 0x06, 0xef, 0x00);

    // FC0012 PLL registers write
    tuner_bridge_write(dev, DEMOD_SLAVE_TER, 0x01, pll.reg1);
    tuner_bridge_write(dev, DEMOD_SLAVE_TER, 0x02, pll.reg2);
    tuner_bridge_write(dev, DEMOD_SLAVE_TER, 0x03, pll.reg3);
    tuner_bridge_write(dev, DEMOD_SLAVE_TER, 0x04, pll.reg4);
    tuner_bridge_write(dev, DEMOD_SLAVE_TER, 0x05, pll.reg5);
    tuner_bridge_write(dev, DEMOD_SLAVE_TER, 0x06, pll.reg6);

    // VCO Calibration
    calibrate_fc0012_vco(dev, DEMOD_SLAVE_TER, pll.reg6, pll.vco_select);

    // Finalization (S3U specific)
    as11_i2c_write_byte(dev, DEMOD_SLAVE_TER, 0x0f, 0x14); // S3U source finalization (0x14)
    as11_i2c_write_byte(dev, DEMOD_SLAVE_TER, 0x01, 0x40); // Reacquire
    as11_i2c_write_byte(dev, DEMOD_SLAVE_TER, 0x23, 0x4c); // Acquisition complete

    // LNA Gain adjustment
    adjust_fc0012_gain(dev, DEMOD_SLAVE_TER);

    // Wait for Demod lock (polled every 5ms up to 200 iterations = 1000ms max)
    for (int retry = 0; retry < 200; ++retry) {
        uint8_t status_b0 = 0, status_80 = 0;
        as11_i2c_read(dev, DEMOD_SLAVE_TER, 0xb0, &status_b0, 1);
        as11_i2c_read(dev, DEMOD_SLAVE_TER, 0x80, &status_80, 1);

        if ((status_b0 & 0x0f) == 0x09) { // Official TC90512 ISDB-T Full Lock State (0x09)
            std::cerr << "[recpx] Signal Locked! (Demod 0xb0 state = 0x" << std::hex << (int)status_b0
                      << std::dec << " after " << (retry * 5) << " ms)" << std::endl;
            return true;
        }

        if (retry % 20 == 0) {
            std::cerr << "[recpx] Demod status (retry " << retry << "): 0xb0=0x"
                      << std::hex << (int)status_b0 << " 0x80=0x" << (int)status_80 << std::dec << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    std::cerr << "[recpx] Signal acquisition in progress (continuing stream)..." << std::endl;
    return true;
}

bool init_tc90512_satellite(libusb_device_handle* dev, const SatFreqConfig& cfg)
{
    std::cerr << "[recpx] Tuning TC90512 for ISDB-S " << cfg.name << " (" << cfg.freq_khz << " kHz)..." << std::endl;

    // SAT UHF Band Selector: 0x00 for Satellite
    as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x14, 0x00);

    // Mute TER TS output to prevent bus collision (reg 0x1d = 0x01)
    as11_i2c_write_byte(dev, DEMOD_SLAVE_TER, 0x1d, 0x01);

    // Enable SAT TS output pins (reg 0x1c = 0x00, reg 0x1f = 0x00)
    as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x1c, 0x00);
    as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x1f, 0x00);

    // Acquisition prefix
    as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x25, 0x00);
    as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x23, 0x4d);

    // Tuner packet writes via DEMOD_SLAVE_SAT 0xfe
    // Packet 1: {0xc0, pkt1[0], pkt1[1], pkt1[2], pkt1[3]} (5 bytes)
    uint8_t p1[5] = {0xc0, cfg.pkt1[0], cfg.pkt1[1], cfg.pkt1[2], cfg.pkt1[3]};
    if (!sat_tuner_write_bytes(dev, p1, 5)) {
        std::cerr << "[recpx] Error: Satellite tuner packet 1 write failed" << std::endl;
        return false;
    }

    // Packet 2: {0xc0, pkt2} (2 bytes)
    uint8_t p2[2] = {0xc0, cfg.pkt2};
    if (!sat_tuner_write_bytes(dev, p2, 2)) {
        std::cerr << "[recpx] Error: Satellite tuner packet 2 write failed" << std::endl;
        return false;
    }

    // 10ms delay between packet 2 and packet 3
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    // Packet 3: {0xc0, pkt3[0], pkt3[1]} (3 bytes)
    uint8_t p3[3] = {0xc0, cfg.pkt3[0], cfg.pkt3[1]};
    if (!sat_tuner_write_bytes(dev, p3, 3)) {
        std::cerr << "[recpx] Error: Satellite tuner packet 3 write failed" << std::endl;
        return false;
    }

    // Packet 4: {0xc0, pkt4} (2 bytes)
    uint8_t p4[2] = {0xc0, cfg.pkt4};
    if (!sat_tuner_write_bytes(dev, p4, 2)) {
        std::cerr << "[recpx] Error: Satellite tuner packet 4 write failed" << std::endl;
        return false;
    }

    // Finalization (S3U SAT specific)
    as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x0f, 0x3c); // SAT afterTune (0x3c)
    as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x03, 0x01); // Reacquire SAT (reg 0x03 = 0x01)
    as11_i2c_write_byte(dev, DEMOD_SLAVE_SAT, 0x23, 0x4c); // Acquisition complete

    // Wait for Demod lock (TC90512 SAT status reg 0xc3, polled every 5ms up to 200 iterations = 1000ms max)
    for (int retry = 0; retry < 200; ++retry) {
        uint8_t status_c3 = 0xff;
        as11_i2c_read(dev, DEMOD_SLAVE_SAT, 0xc3, &status_c3, 1);

        uint8_t cn_buf[2] = {0};
        as11_i2c_read(dev, DEMOD_SLAVE_SAT, 0xbc, cn_buf, 2);
        uint16_t raw_cn = (static_cast<uint16_t>(cn_buf[0]) << 8) | cn_buf[1];

        bool locked = ((status_c3 & 0x10) == 0); // bit 4 == 0 means LOCKED

        if (locked) {
            std::cerr << "[recpx] Satellite Signal Locked! (" << cfg.name << " 0xc3=0x"
                      << std::hex << (int)status_c3 << std::dec << " CN_raw=" << raw_cn
                      << " after " << (retry * 5) << " ms)" << std::endl;
            return true;
        }

        if (retry % 20 == 0) {
            std::cerr << "[recpx] Sat Demod status (retry " << retry << "): 0xc3=0x"
                      << std::hex << (int)status_c3 << std::dec << " raw_cn=0x"
                      << std::hex << raw_cn << std::dec << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    std::cerr << "[recpx] Satellite signal acquisition in progress (continuing stream)..." << std::endl;
    return true;
}

bool as11_sysctrl_read(libusb_device_handle* dev, uint8_t reg, uint8_t* val)
{
    unsigned char resp[2] = {0};
    uint16_t v = reg;
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::SysCtrlRead),
                                      v, 0, resp, 2, 1000);
    if (ret == 2 && resp[0] == 1) {
        *val = resp[1];
        return true;
    }
    return false;
}

bool as11_sysctrl_write(libusb_device_handle* dev, uint8_t reg, uint8_t val)
{
    uint16_t v = (static_cast<uint16_t>(val) << 8) | reg;
    unsigned char resp[2] = {0};
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::SysCtrlWrite),
                                      v, 0, resp, 2, 1000);
    return ret == 2 && resp[0] == 1;
}

bool as11_reset_channel(libusb_device_handle* dev, uint8_t channel_idx)
{
    // make_reset_channel(local, 1): wValue = setup_word(local, 1) = (1 << 8) | local
    uint16_t v = (static_cast<uint16_t>(1) << 8) | channel_idx;
    unsigned char resp[1] = {0};
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::ResetChannel),
                                      v, 0, resp, 1, 1000);
    return ret >= 0 && resp[0] == 1;
}

bool as11_write_enc_reg(libusb_device_handle* dev, uint8_t reg, uint8_t val)
{
    uint16_t v = (static_cast<uint16_t>(val) << 8) | reg;
    unsigned char resp[2] = {0};
    int ret = libusb_control_transfer(dev, 0xc0, static_cast<uint8_t>(As11Request::WriteEncryptionRegister),
                                      v, 0, resp, 1, 1000);
    return ret >= 0 && resp[0] == 1;
}

bool open_ts_gate_and_derive_key(libusb_device_handle* dev, DesDecryptor* decryptor, uint8_t* out_seed)
{
    // Step 1: Get 16-byte link seed from AS11 (bRequest 0x1a)
    uint8_t link_seed[16] = {0};
    if (!as11_get_random_seed(dev, link_seed)) {
        std::cerr << "[recpx] Error: Failed to get random seed from AS11" << std::endl;
        return false;
    }

    std::cerr << "[recpx] Device Random Seed (16B): ";
    for (int i = 0; i < 16; ++i) {
        std::cerr << std::hex << std::setw(2) << std::setfill('0') << (int)link_seed[i] << " ";
        if (out_seed) out_seed[i] = link_seed[i];
    }
    std::cerr << std::dec << std::endl;

    // Step 2: Derive DES keys and XOR state
    TransportMaterialV7 material{};
    if (!derive_transport_material_v7(link_seed, &material)) {
        std::cerr << "[recpx] Error: Failed to derive transport material" << std::endl;
        return false;
    }

    decryptor->init(material);
    std::cerr << "[recpx] Transport Transform V7 keys derived and initialized." << std::endl;

    // Step 3: Configure AS11 SysCtrl reg 0x06 (Official driver reads reg 0x06 and clears bit 2: & ~0x04)
    uint8_t sysctrl_06 = 0;
    if (as11_sysctrl_read(dev, 0x06, &sysctrl_06)) {
        std::cerr << "[recpx] AS11 SysCtrl reg 0x06 initial: 0x" << std::hex << (int)sysctrl_06 << std::dec << std::endl;
        sysctrl_06 &= ~0x04;
        as11_sysctrl_write(dev, 0x06, sysctrl_06);
        std::cerr << "[recpx] AS11 SysCtrl reg 0x06 set to: 0x" << std::hex << (int)sysctrl_06 << std::dec << std::endl;
    } else {
        std::cerr << "[recpx] Warning: failed to read SysCtrl reg 0x06, fallback to 0x0a" << std::endl;
        as11_sysctrl_write(dev, 0x06, 0x0a);
    }

    // Step 4: Reset channel 0 (cmd 0x09: Pipe 0 for S3U)
    as11_reset_channel(dev, 0);

    // Step 5: Configure AS11 Channel Filter 0x40 PID Boundary (Pass all 0x1fff PIDs)
    uint8_t boundary[2] = {0x1f, 0xff};
    as11_cf_write(dev, 0x41, boundary, 2);
    as11_cf_write(dev, 0x43, boundary, 2);

    // Step 6: Filter Input ON (0x40 = 0x07)
    as11_cf_write_byte(dev, 0x40, 0x07);

    return true;
}

void trigger_stream_start(libusb_device_handle* dev, const uint8_t* link_seed)
{
    // Step 7: StartDSC on Lane 0 (cmd 0x06)
    if (!as11_start_dsc(dev, 0)) {
        std::cerr << "[recpx] Warning: StartDSC lane 0 command failed" << std::endl;
    }

    // Step 8: Filter Run ON (0x40 = 0x0f: Input ON + Run ON)
    as11_cf_write_byte(dev, 0x40, 0x0f);

    // Step 9: Apply Link Seed directly to ASIE5606 via I2C 0x4a reg 0x10..0x1f
    std::cerr << "[recpx] Applying link seed to ASIE5606 (I2C 0x4a reg 0x10..0x1f)..." << std::endl;
    for (size_t i = 0; i < 16; ++i) {
        as11_i2c_write_byte(dev, 0x4a, static_cast<uint8_t>(0x10 + i), link_seed[i]);
    }

    // Step 10: Open ASIE5606 TS Output Gate (reg 0x05 = 0xb0: Bit 7 Enable + Bit 5 SAT + Bit 4 TER)
    as11_i2c_write_byte(dev, 0x4a, 0x05, 0xb0);
    uint8_t c05 = 0;
    as11_i2c_read(dev, 0x4a, 0x05, &c05, 1);
    std::cerr << "[recpx] ASIE5606 TS Output Gate (reg 0x05) readback: 0x" << std::hex << (int)c05 << std::dec << std::endl;

    // Step 11: Start Encryption Stream (cmd 0x13: reg 0x01 = 0x80)
    as11_write_enc_reg(dev, 0x01, 0x80);

    std::cerr << "[recpx] TS FIFO gate opened and streaming started on Pipe 0 (EP 0x81)." << std::endl;
}

void close_ts_gate(libusb_device_handle* dev)
{
    std::cerr << "[recpx] Stopping stream and closing TS gate..." << std::endl;
    as11_write_enc_reg(dev, 0x01, 0x00);
    as11_stop_dsc(dev, 0);
    as11_cf_write_byte(dev, 0x40, 0x00);
    as11_i2c_write_byte(dev, 0x4a, 0x05, 0x00);
    for (size_t i = 0; i < 16; ++i) {
        as11_i2c_write_byte(dev, 0x4a, static_cast<uint8_t>(0x10 + i), 0x00);
    }
}

struct StreamContext {
    DesDecryptor* decryptor = nullptr;
    int out_fd = -1;
    std::atomic<size_t> total_packets{0};
    std::atomic<size_t> total_bytes{0};
    std::atomic<bool> first_chunk{true};
    std::atomic<bool> active{true};
    std::chrono::steady_clock::time_point init_start_time;
    std::atomic<int> pending_transfers{0};

    // Pre-allocated lock-free ring buffer
    std::vector<std::vector<uint8_t>> ring_slots;
    std::vector<size_t> ring_slot_lengths;
    std::atomic<size_t> ring_head{0};
    std::atomic<size_t> ring_tail{0};
    std::atomic<size_t> dropped_chunks{0};

    std::mutex cv_mutex;
    std::condition_variable cv;

#ifdef USE_B25
    bool b25_enabled{false};
    ARIB_STD_B25* b25{nullptr};
#endif

    StreamContext() {
        ring_slots.resize(RING_SLOTS, std::vector<uint8_t>(URB_BUFFER_SIZE));
        ring_slot_lengths.resize(RING_SLOTS, 0);
    }
};

void writer_thread_func(StreamContext* ctx)
{
    // Allocate space for up to maximum packets in a chunk plus carry packets
    std::vector<uint8_t> dec_buffer(URB_BUFFER_SIZE + TS_PACKET_SIZE * 2);
    std::vector<uint8_t> carry_buffer(TS_PACKET_SIZE);
    size_t carry_len = 0;

    while (true) {
        size_t tail = ctx->ring_tail.load(std::memory_order_relaxed);
        if (tail == ctx->ring_head.load(std::memory_order_acquire)) {
            if (!ctx->active) break;
            std::unique_lock<std::mutex> lock(ctx->cv_mutex);
            ctx->cv.wait_for(lock, std::chrono::milliseconds(10), [ctx] {
                return ctx->ring_tail.load(std::memory_order_relaxed) !=
                       ctx->ring_head.load(std::memory_order_acquire) || !ctx->active;
            });
            continue;
        }

        const uint8_t* buf = ctx->ring_slots[tail].data();
        size_t len = ctx->ring_slot_lengths[tail];
        size_t offset = 0;
        size_t dec_out_len = 0;
        size_t packets_in_urb = 0;

        // 1. If we have leftover bytes from previous URB, complete the TS packet
        if (carry_len > 0) {
            size_t needed = TS_PACKET_SIZE - carry_len;
            if (len >= needed) {
                memcpy(carry_buffer.data() + carry_len, buf, needed);
                if (carry_buffer[0] == 0x47) {
                    ctx->decryptor->decrypt_packet(carry_buffer.data(), &dec_buffer[dec_out_len]);
                    dec_out_len += TS_PACKET_SIZE;
                    packets_in_urb++;
                    offset = needed;
                    carry_len = 0;
                } else {
                    // Carry packet did not start with 0x47 (e.g. initial out of sync), reset
                    carry_len = 0;
                    offset = 0;
                }
            } else {
                memcpy(carry_buffer.data() + carry_len, buf, len);
                carry_len += len;
                offset = len;
            }
        }

        // 2. Process full TS packets in the current URB
        while (offset + TS_PACKET_SIZE <= len) {
            if (buf[offset] != 0x47) {
                offset++;
                continue;
            }
            ctx->decryptor->decrypt_packet(&buf[offset], &dec_buffer[dec_out_len]);
            dec_out_len += TS_PACKET_SIZE;
            packets_in_urb++;
            offset += TS_PACKET_SIZE;
        }

        // 3. Save leftover bytes for the next URB
        if (offset < len) {
            size_t leftover = len - offset;
            if (leftover < TS_PACKET_SIZE) {
                memcpy(carry_buffer.data(), &buf[offset], leftover);
                carry_len = leftover;
            } else {
                carry_len = 0;
            }
        } else {
            carry_len = 0;
        }

        // 4. Output decrypted packets (with optional B25 descrambling)
        if (dec_out_len > 0 && ctx->out_fd >= 0) {
#ifdef USE_B25
            if (ctx->b25_enabled && ctx->b25) {
                ARIB_STD_B25_BUFFER sbuf;
                sbuf.data = dec_buffer.data();
                sbuf.size = static_cast<uint32_t>(dec_out_len);

                int put_ret = ctx->b25->put(ctx->b25, &sbuf);
                if (put_ret >= 0) {
                    ARIB_STD_B25_BUFFER dbuf;
                    while (ctx->b25->get(ctx->b25, &dbuf) >= 0 && dbuf.size > 0) {
                        size_t written_total = 0;
                        while (written_total < dbuf.size) {
                            ssize_t w = write(ctx->out_fd, dbuf.data + written_total, dbuf.size - written_total);
                            if (w > 0) {
                                written_total += static_cast<size_t>(w);
                            } else if (w < 0 && (errno == EINTR || errno == EAGAIN)) {
                                continue;
                            } else {
                                break;
                            }
                        }
                        ctx->total_packets += (dbuf.size / TS_PACKET_SIZE);
                        ctx->total_bytes += dbuf.size;
                    }
                } else {
                    std::cerr << "\n[recpx] Warning: ARIB_STD_B25::put error: " << put_ret << std::endl;
                }
            } else
#endif
            {
                size_t written_total = 0;
                while (written_total < dec_out_len) {
                    ssize_t w = write(ctx->out_fd, dec_buffer.data() + written_total, dec_out_len - written_total);
                    if (w > 0) {
                        written_total += static_cast<size_t>(w);
                    } else if (w < 0 && (errno == EINTR || errno == EAGAIN)) {
                        continue;
                    } else {
                        break;
                    }
                }
                ctx->total_packets += packets_in_urb;
                ctx->total_bytes += dec_out_len;
            }
        }

        ctx->ring_tail.store((tail + 1) % RING_SLOTS, std::memory_order_release);
    }

#ifdef USE_B25
    // Flush remaining packets in B25 decoder on exit
    if (ctx->b25_enabled && ctx->b25 && ctx->out_fd >= 0) {
        ctx->b25->flush(ctx->b25);
        ARIB_STD_B25_BUFFER dbuf;
        while (ctx->b25->get(ctx->b25, &dbuf) >= 0 && dbuf.size > 0) {
            size_t written_total = 0;
            while (written_total < dbuf.size) {
                ssize_t w = write(ctx->out_fd, dbuf.data + written_total, dbuf.size - written_total);
                if (w > 0) {
                    written_total += static_cast<size_t>(w);
                } else if (w < 0 && (errno == EINTR || errno == EAGAIN)) {
                    continue;
                } else {
                    break;
                }
            }
            ctx->total_packets += (dbuf.size / TS_PACKET_SIZE);
            ctx->total_bytes += dbuf.size;
        }
    }
#endif
}

static void LIBUSB_CALL cb_bulk_transfer(struct libusb_transfer* transfer)
{
    StreamContext* ctx = static_cast<StreamContext*>(transfer->user_data);
    if (!ctx) return;

    if (transfer->status == LIBUSB_TRANSFER_COMPLETED && transfer->actual_length > 0) {
        if (ctx->first_chunk.exchange(false)) {
            auto now = std::chrono::steady_clock::now();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - ctx->init_start_time).count();
            std::cerr << "\n[recpx] >>> First TS stream packet received! (Zap latency: "
                      << ms << " ms, first URB: " << transfer->actual_length << " bytes) <<<" << std::endl;
        }
        size_t head = ctx->ring_head.load(std::memory_order_relaxed);
        size_t next_head = (head + 1) % RING_SLOTS;
        if (next_head != ctx->ring_tail.load(std::memory_order_acquire)) {
            memcpy(ctx->ring_slots[head].data(), transfer->buffer, transfer->actual_length);
            ctx->ring_slot_lengths[head] = transfer->actual_length;
            ctx->ring_head.store(next_head, std::memory_order_release);
            ctx->cv.notify_one();
        } else {
            ctx->dropped_chunks.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (transfer->status != LIBUSB_TRANSFER_CANCELLED && transfer->status != LIBUSB_TRANSFER_COMPLETED) {
        std::cerr << "[recpx] Bulk transfer status: " << transfer->status << std::endl;
    }

    // Resubmit URB if still active, otherwise mark completion
    if (ctx->active && g_running && transfer->status != LIBUSB_TRANSFER_CANCELLED) {
        if (libusb_submit_transfer(transfer) != 0) {
            ctx->pending_transfers.fetch_sub(1, std::memory_order_acq_rel);
        }
    } else {
        ctx->pending_transfers.fetch_sub(1, std::memory_order_acq_rel);
    }
}

struct ChannelSelection {
    bool is_satellite{false};
    int terrestrial_ch{27};
    const SatFreqConfig* sat_cfg{nullptr};
};

ChannelSelection parse_channel(const std::string& ch_str)
{
    ChannelSelection sel{};
    std::string upper = ch_str;
    for (char& c : upper) c = static_cast<char>(::toupper(static_cast<unsigned char>(c)));

    // Strip sub-channel suffix (e.g. "BS15_0" -> "BS15", "CS02_0" -> "CS02")
    size_t underscore_pos = upper.find('_');
    if (underscore_pos != std::string::npos) {
        upper = upper.substr(0, underscore_pos);
    }

    // Check if it matches any SatFreqConfig name (e.g. "BS01", "BS1", "CS02", "CS2")
    for (const auto& cfg : kSatFreqConfigs) {
        if (upper == cfg.name) {
            sel.is_satellite = true;
            sel.sat_cfg = &cfg;
            return sel;
        }
        // Also support single digit: "BS1" -> "BS01", "CS2" -> "CS02"
        std::string alt = cfg.name;
        if (alt.size() == 4 && alt[2] == '0') {
            alt.erase(2, 1);
            if (upper == alt) {
                sel.is_satellite = true;
                sel.sat_cfg = &cfg;
                return sel;
            }
        }
    }

    // Check if numeric (frequency or channel number)
    try {
        size_t idx = 0;
        uint32_t val = std::stoul(upper, &idx);
        if (idx == upper.size()) {
            if (val >= 1000000) { // Frequency in kHz (e.g. 11996000)
                for (const auto& cfg : kSatFreqConfigs) {
                    if (cfg.freq_khz == val) {
                        sel.is_satellite = true;
                        sel.sat_cfg = &cfg;
                        return sel;
                    }
                }
            } else if (val >= 13 && val <= 62) {
                sel.is_satellite = false;
                sel.terrestrial_ch = static_cast<int>(val);
                return sel;
            }
        }
    } catch (...) {}

    // Default fallback
    std::cerr << "[recpx] Warning: Unrecognized channel '" << ch_str << "', defaulting to ISDB-T 27" << std::endl;
    sel.is_satellite = false;
    sel.terrestrial_ch = 27;
    return sel;
}

} // namespace

int main(int argc, char* argv[])
{
    std::string channel_str = "27";
    int duration_sec = 0; // default 0 (infinite) for streaming / Mirakurun
    std::string out_path = "-"; // default to stdout
    int lnb_mode = 0; // 0: OFF (default, safe for apartments/CATV), 1: 15V ON
    bool use_b25 = false;
    int b25_strip = 0;

    static struct option long_options[] = {
        {"channel",  required_argument, 0, 'c'},
        {"duration", required_argument, 0, 't'},
        {"output",   required_argument, 0, 'o'},
        {"lnb",      required_argument, 0, 'l'},
        {"b25",      no_argument,       0, 'b'},
        {"strip",    no_argument,       0, 's'},
        {"help",     no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int opt;
    int option_index = 0;
    while ((opt = getopt_long(argc, argv, "c:t:o:l:bsh", long_options, &option_index)) != -1) {
        switch (opt) {
        case 'c':
            channel_str = optarg;
            break;
        case 't':
            duration_sec = std::stoi(optarg);
            break;
        case 'o':
            out_path = optarg;
            break;
        case 'l':
            if (std::string(optarg) == "1" || std::string(optarg) == "on" || std::string(optarg) == "ON" || std::string(optarg) == "15v" || std::string(optarg) == "15V") {
                lnb_mode = 1;
            } else {
                lnb_mode = 0;
            }
            break;
        case 'b':
            use_b25 = true;
            break;
        case 's':
            b25_strip = 1;
            break;
        case 'h':
        default:
            std::cerr << "Usage: " << argv[0] << " [--b25] [--strip] [-c <channel (13-62, BS01..BS23, CS02..CS24)>] [-t <duration_sec (0=infinite)>] [-o <output_file / ->] [-l <1|0 (default: 0)>] [channel] [duration] [output]" << std::endl;
            std::cerr << "Examples:" << std::endl;
            std::cerr << "  " << argv[0] << " --b25 27 10 out.ts         # Record decrypted ISDB-T 27ch for 10s to file" << std::endl;
            std::cerr << "  " << argv[0] << " --b25 BS15 0 -             # Stream decrypted ISDB-S BS15 (NHK BS) to stdout" << std::endl;
            std::cerr << "  " << argv[0] << " -l 1 --b25 BS15 10 out.ts  # Record BS15 with LNB 15V ON and B25 decrypted" << std::endl;
            std::cerr << "  " << argv[0] << " CS02 10 out_cs.ts          # Record raw ISDB-S CS02 for 10s to file" << std::endl;
            return 1;
        }
    }

    // Flexible positional argument parser
    // Supports:
    //   recpx 27
    //   recpx BS15
    //   recpx BS15 -
    //   recpx BS15 10 out.ts
    //   recpx --b25 27 - -
    //   recpx --b25 BS15 0 -
    bool got_channel = false;
    while (optind < argc) {
        std::string arg = argv[optind++];
        if (arg == "--b25") {
            use_b25 = true;
        } else if (arg == "--strip") {
            b25_strip = 1;
        } else if (!got_channel && arg != "-") {
            channel_str = arg;
            got_channel = true;
        } else if (duration_sec == 0 && !arg.empty() && std::all_of(arg.begin(), arg.end(), ::isdigit)) {
            duration_sec = std::stoi(arg);
        } else {
            out_path = arg;
        }
    }

    ChannelSelection sel = parse_channel(channel_str);

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    int out_fd = STDOUT_FILENO;
    if (out_path != "-") {
        out_fd = open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out_fd < 0) {
            std::perror("[recpx] Failed to open output file");
            return 1;
        }
    }

    auto init_start_time = std::chrono::steady_clock::now();
    auto get_elapsed_ms = [&init_start_time]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - init_start_time).count();
    };

    if (libusb_init(nullptr) < 0) {
        std::cerr << "[recpx] Failed to initialize libusb" << std::endl;
        return 1;
    }

    libusb_device_handle* dev = libusb_open_device_with_vid_pid(nullptr, USB_VID_PLEX, USB_PID_S3U);
    if (!dev) {
        std::cerr << "[recpx] PX-S3U device (0b06:0001) not found!" << std::endl;
        std::cerr << "        If device is cold (1738:5211), load firmware first via as11loader." << std::endl;
        libusb_exit(nullptr);
        return 1;
    }

    libusb_detach_kernel_driver(dev, 0);
    if (libusb_claim_interface(dev, 0) < 0) {
        std::cerr << "[recpx] Failed to claim USB interface 0" << std::endl;
        libusb_close(dev);
        libusb_exit(nullptr);
        return 1;
    }
    std::cerr << "[recpx] USB device claimed (+" << get_elapsed_ms() << " ms)" << std::endl;

    // Execute hardware init sequence
    power_up_s3u(dev, lnb_mode);
    check_and_init_asie5606(dev);
    init_demod_and_tuner_hardware(dev);
    std::cerr << "[recpx] Hardware powered & initialized (+" << get_elapsed_ms() << " ms)" << std::endl;

    if (sel.is_satellite) {
        if (!init_tc90512_satellite(dev, *sel.sat_cfg)) {
            std::cerr << "[recpx] Warning: Satellite tuning incomplete, attempting capture anyway..." << std::endl;
        }
    } else {
        if (!init_tc90512_terrestrial(dev, sel.terrestrial_ch)) {
            std::cerr << "[recpx] Warning: Terrestrial tuning incomplete, attempting capture anyway..." << std::endl;
        }
    }
    std::cerr << "[recpx] Tuning & signal lock complete (+" << get_elapsed_ms() << " ms)" << std::endl;

    libusb_clear_halt(dev, EP_BULK_IN);

    DesDecryptor decryptor;
    uint8_t link_seed[16] = {0};
    if (!open_ts_gate_and_derive_key(dev, &decryptor, link_seed)) {
        std::cerr << "[recpx] Failed to prepare TS gate" << std::endl;
        close_ts_gate(dev);
        libusb_release_interface(dev, 0);
        libusb_close(dev);
        libusb_exit(nullptr);
        return 1;
    }

    StreamContext stream_ctx;
    stream_ctx.decryptor = &decryptor;
    stream_ctx.out_fd = out_fd;
    stream_ctx.init_start_time = init_start_time;

#ifdef USE_B25
    ARIB_STD_B25* b25 = nullptr;
    B_CAS_CARD* bcas = nullptr;
    if (use_b25) {
        b25 = create_arib_std_b25();
        if (!b25) {
            std::cerr << "[recpx] Error: Failed to create ARIB_STD_B25 decoder" << std::endl;
            close_ts_gate(dev);
            libusb_release_interface(dev, 0);
            libusb_close(dev);
            libusb_exit(nullptr);
            return 1;
        }
        b25->set_multi2_round(b25, 4);
        b25->set_strip(b25, b25_strip);
        b25->set_emm_proc(b25, 0);

        bcas = create_b_cas_card();
        if (!bcas) {
            std::cerr << "[recpx] Error: Failed to create B_CAS_CARD reader" << std::endl;
            b25->release(b25);
            close_ts_gate(dev);
            libusb_release_interface(dev, 0);
            libusb_close(dev);
            libusb_exit(nullptr);
            return 1;
        }
        int code = bcas->init(bcas);
        if (code < 0) {
            std::cerr << "[recpx] Warning: B_CAS_CARD::init() returned " << code
                      << " (card reader or remote B-CAS not responding?)" << std::endl;
        } else {
            std::cerr << "[recpx] B-CAS card initialized successfully (+" << get_elapsed_ms() << " ms)" << std::endl;
        }
        b25->set_b_cas_card(b25, bcas);
        b25->set_unit_size(b25, TS_PACKET_SIZE);

        stream_ctx.b25_enabled = true;
        stream_ctx.b25 = b25;
    }
#else
    if (use_b25) {
        std::cerr << "[recpx] Error: Built without B25 support (recompile with USE_B25=1)" << std::endl;
        close_ts_gate(dev);
        libusb_release_interface(dev, 0);
        libusb_close(dev);
        libusb_exit(nullptr);
        return 1;
    }
#endif

    std::thread writer_thread(writer_thread_func, &stream_ctx);

    // Allocate and queue URBs BEFORE triggering hardware stream
    std::vector<std::vector<uint8_t>> urb_buffers(NUM_URBS, std::vector<uint8_t>(URB_BUFFER_SIZE));
    std::vector<struct libusb_transfer*> transfers(NUM_URBS, nullptr);

    for (size_t i = 0; i < NUM_URBS; ++i) {
        transfers[i] = libusb_alloc_transfer(0);
        if (!transfers[i]) {
            std::cerr << "[recpx] Error: Failed to allocate libusb transfer " << i << std::endl;
            return 1;
        }
        libusb_fill_bulk_transfer(transfers[i], dev, EP_BULK_IN,
                                  urb_buffers[i].data(), static_cast<int>(URB_BUFFER_SIZE),
                                  cb_bulk_transfer, &stream_ctx, 0);
        stream_ctx.pending_transfers.fetch_add(1, std::memory_order_acq_rel);
        int ret = libusb_submit_transfer(transfers[i]);
        if (ret != 0) {
            std::cerr << "[recpx] Error: Failed to submit initial transfer " << i << ": " << libusb_error_name(ret) << std::endl;
            stream_ctx.pending_transfers.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    std::cerr << "[recpx] " << NUM_URBS << " bulk URBs queued (+" << get_elapsed_ms() << " ms)" << std::endl;

    // Trigger hardware stream in proven golden order
    trigger_stream_start(dev, link_seed);
    std::cerr << "[recpx] Stream trigger complete, listening for TS data... (+" << get_elapsed_ms() << " ms)" << std::endl;

    std::cerr << "[recpx] Recording channel " << channel_str << " for "
              << (duration_sec > 0 ? std::to_string(duration_sec) + " seconds" : "infinite")
              << "..." << std::endl;

    // Dedicated high-speed USB event loop thread
    std::thread usb_thread([&stream_ctx]() {
        while (stream_ctx.pending_transfers.load(std::memory_order_acquire) > 0) {
            struct timeval tv = {0, 5000}; // 5ms
            libusb_handle_events_timeout_completed(nullptr, &tv, nullptr);
        }
    });

    auto start_time = std::chrono::steady_clock::now();
    auto last_report = start_time;

    while (g_running) {
        if (duration_sec > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - start_time).count();
            if (elapsed >= duration_sec) {
                break;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_report).count() >= 1) {
            std::cerr << "\r[recpx] Rec: " << (stream_ctx.total_bytes / 1024) << " KB ("
                      << stream_ctx.total_packets << " packets)   " << std::flush;
            last_report = now;
        }
    }

    auto stop_start = std::chrono::steady_clock::now();
    std::cerr << "\n[recpx] Stopping capture..." << std::endl;
    stream_ctx.active = false;
    stream_ctx.cv.notify_all();

    // Cancel transfers
    for (size_t i = 0; i < NUM_URBS; ++i) {
        if (transfers[i]) {
            libusb_cancel_transfer(transfers[i]);
        }
    }

    if (usb_thread.joinable()) {
        usb_thread.join();
    }
    if (writer_thread.joinable()) {
        writer_thread.join();
    }

    for (size_t i = 0; i < NUM_URBS; ++i) {
        if (transfers[i]) {
            libusb_free_transfer(transfers[i]);
        }
    }

#ifdef USE_B25
    if (b25) {
        b25->release(b25);
        b25 = nullptr;
    }
    if (bcas) {
        bcas->release(bcas);
        bcas = nullptr;
    }
#endif

    close_ts_gate(dev);
    libusb_release_interface(dev, 0);
    libusb_close(dev);
    libusb_exit(nullptr);

    if (out_fd != STDOUT_FILENO) {
        close(out_fd);
    }

    auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - stop_start).count();
    std::cerr << "[recpx] Clean shutdown complete in " << stop_ms << " ms." << std::endl;

    std::cerr << "[recpx] Recording complete: " << stream_ctx.total_packets << " packets ("
              << (stream_ctx.total_bytes / 1024.0 / 1024.0) << " MB) received." << std::endl;

    return 0;
}
