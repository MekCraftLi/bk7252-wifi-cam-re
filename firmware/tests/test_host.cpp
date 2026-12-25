#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../config/app_config.hpp"
#include "../config/board_config.hpp"
#include "../config/gc0312_regs.hpp"
#include "../config/storage_layout.hpp"
#include "../core/interfaces.hpp"
#include "../core/rpc_codec.hpp"
#include "../core/status.hpp"
#include "../core/types.hpp"
#include "../drivers/fat32_fs.hpp"
#include "../protocol/rpc_dispatcher.hpp"
#include "../protocol/rpc_stream_rx.hpp"
#include "../services/auth_service.hpp"
#include "../services/battery_buffer.hpp"
#include "../services/boot_guard.hpp"
#include "../services/camera_service.hpp"
#include "../services/config_service.hpp"
#include "../services/http_push.hpp"
#include "../services/log_service.hpp"
#include "../services/monitor_service.hpp"
#include "../services/ota_service.hpp"
#include "../services/sleep_policy.hpp"
#include "../utils/battery.hpp"
#include "../utils/byte_order.hpp"
#include "../utils/crc.hpp"
#include "../utils/ring_buffer.hpp"

using bk::core::ConfigKey;
using bk::core::RpcCmd;
using bk::core::RpcStatus;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

static uint8_t g_flash[bk::config::kFlashTotalSize];
static uint8_t g_payload[1024];
static uint8_t g_big[1025];
static uint8_t g_rbl[2048];
static uint8_t g_bad_rbl[2048];

static void flash_erase_all() {
    std::memset(g_flash, 0xFF, sizeof(g_flash));
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool equals_hex(const uint8_t* data, size_t len, const char* hex) {
    for (size_t i = 0; i < len; ++i) {
        const int hi = hex_nibble(hex[2u * i]);
        const int lo = hex_nibble(hex[2u * i + 1u]);
        if (hi < 0 || lo < 0) return false;
        if (data[i] != static_cast<uint8_t>((hi << 4) | lo)) return false;
    }
    return hex[2u * len] == '\0';
}

static void copy_fixed(char* dst, size_t cap, const char* src) {
    std::memset(dst, 0, cap);
    size_t n = std::strlen(src);
    if (n >= cap) n = cap - 1u;
    std::memcpy(dst, src, n);
}

/* ------------------------------------------------------------------ fakes */

struct FakeFlash : bk::core::IFlashBackend {
    uint8_t* mem;
    uint32_t size;
    bool fail_read;
    bool fail_erase;
    bool fail_write;
    int reads;
    int erases;
    int writes;

    explicit FakeFlash(uint8_t* m, uint32_t s)
        : mem(m),
          size(s),
          fail_read(false),
          fail_erase(false),
          fail_write(false),
          reads(0),
          erases(0),
          writes(0) {}

    RpcStatus read(uint32_t addr, uint8_t* out, uint32_t len) override {
        ++reads;
        if (fail_read || out == nullptr || addr > size || len > size - addr)
            return RpcStatus::Fs;
        std::memcpy(out, mem + addr, len);
        return RpcStatus::Ok;
    }
    RpcStatus erase_sector(uint32_t addr) override {
        ++erases;
        if (fail_erase || (addr & 0xFFFu) != 0u || addr > size ||
            4096u > size - addr)
            return RpcStatus::Fs;
        std::memset(mem + addr, 0xFF, 4096u);
        return RpcStatus::Ok;
    }
    RpcStatus write(uint32_t addr, const uint8_t* data,
                    uint32_t len) override {
        ++writes;
        if (fail_write || data == nullptr || addr > size ||
            len > size - addr)
            return RpcStatus::Fs;
        for (uint32_t i = 0; i < len; ++i) {
            mem[addr + i] = static_cast<uint8_t>(mem[addr + i] & data[i]);
        }
        return RpcStatus::Ok;
    }
};

struct FakeGpio : bk::core::IGpioDriver {
    uint8_t levels[40];
    int writes;

    FakeGpio() : levels{}, writes(0) {}
    void init() override {}
    bool read_pin(uint8_t pin) override {
        return pin < 40u && levels[pin] != 0u;
    }
    void write_pin(uint8_t pin, bool level) override {
        if (pin < 40u) levels[pin] = level ? 1u : 0u;
        ++writes;
    }
};

struct FakeAdc : bk::core::ISaradcDriver {
    uint16_t mv;
    bool valid;
    uint8_t last_channel;
    int reads;

    FakeAdc() : mv(3700), valid(true), last_channel(0xFFu), reads(0) {}
    void init() override {}
    bool read(uint8_t channel, bk::core::BatteryReading& out) override {
        ++reads;
        last_channel = channel;
        out = bk::core::BatteryReading{};
        out.millivolts = mv;
        out.raw = mv;
        out.valid = valid ? 1u : 0u;
        out.channel = channel;
        return valid;
    }
};

struct FakeStorage : bk::core::IStorageDriver {
    static constexpr size_t kCap = 2048u;
    static constexpr size_t kMaxEntries = 4u;
    bool mounted;
    uint8_t file_data[kCap];
    uint32_t file_size_bytes;
    char file_path[64];
    uint8_t written[kCap];
    uint32_t written_len;
    char written_path[64];
    bk::core::SdFileEntry entries[kMaxEntries];
    size_t entry_count;
    int read_calls;
    int write_calls;
    int delete_calls;
    RpcStatus write_status;
    bool fail_read;

    FakeStorage()
        : mounted(true),
          file_data{},
          file_size_bytes(0),
          file_path{},
          written{},
          written_len(0),
          written_path{},
          entries{},
          entry_count(0),
          read_calls(0),
          write_calls(0),
          delete_calls(0),
          write_status(RpcStatus::Ok),
          fail_read(false) {}

    void set_file(const char* path, const uint8_t* data, uint32_t len) {
        if (len > kCap) len = static_cast<uint32_t>(kCap);
        copy_fixed(file_path, sizeof(file_path), path);
        if (len != 0u && data != nullptr) std::memcpy(file_data, data, len);
        file_size_bytes = len;
    }

    RpcStatus mount() override {
        mounted = true;
        return RpcStatus::Ok;
    }
    bool is_mounted() override { return mounted; }
    RpcStatus info(bk::core::SdInfo& out) override {
        std::memset(&out, 0, sizeof(out));
        out.mounted = mounted ? 1u : 0u;
        out.card_type = 1u;
        out.capacity_bytes = 1024u * 1024u;
        out.free_bytes = 512u * 1024u;
        return RpcStatus::Ok;
    }
    RpcStatus list(const char* dir, bk::core::SdFileEntry* out,
                   size_t max_entries, size_t& out_count) override {
        (void)dir;
        if (!mounted) return RpcStatus::NoCard;
        out_count = 0u;
        if (out == nullptr) return RpcStatus::BadArg;
        for (size_t i = 0; i < entry_count && i < max_entries; ++i) {
            out[i] = entries[i];
            ++out_count;
        }
        return RpcStatus::Ok;
    }
    RpcStatus file_size(const char* path, uint32_t& out_size) override {
        if (!mounted) return RpcStatus::NoCard;
        if (path == nullptr || std::strcmp(path, file_path) != 0)
            return RpcStatus::Fs;
        out_size = file_size_bytes;
        return RpcStatus::Ok;
    }
    RpcStatus read_file(const char* path, uint32_t offset, uint8_t* out,
                        size_t len, size_t& out_read) override {
        if (!mounted) return RpcStatus::NoCard;
        if (fail_read) return RpcStatus::Fs;
        if (path == nullptr || std::strcmp(path, file_path) != 0)
            return RpcStatus::Fs;
        if (out == nullptr) return RpcStatus::BadArg;
        out_read = 0u;
        if (offset >= file_size_bytes) return RpcStatus::Ok;
        size_t avail = static_cast<size_t>(file_size_bytes - offset);
        size_t take = len < avail ? len : avail;
        std::memcpy(out, file_data + offset, take);
        out_read = take;
        ++read_calls;
        return RpcStatus::Ok;
    }
    RpcStatus write_file(const char* path, const uint8_t* data,
                         size_t len) override {
        if (!mounted) return RpcStatus::NoCard;
        if (write_status != RpcStatus::Ok) return write_status;
        if (path == nullptr || len > kCap) return RpcStatus::BadArg;
        if (len != 0u && data == nullptr) return RpcStatus::BadArg;
        const size_t n = std::strlen(path);
        if (n >= sizeof(written_path)) return RpcStatus::BadLen;
        std::memcpy(written_path, path, n + 1u);
        if (len != 0u) std::memcpy(written, data, len);
        written_len = static_cast<uint32_t>(len);
        ++write_calls;
        return RpcStatus::Ok;
    }
    RpcStatus delete_file(const char* path) override {
        if (!mounted) return RpcStatus::NoCard;
        ++delete_calls;
        if (path != nullptr && std::strcmp(path, file_path) == 0) {
            file_size_bytes = 0u;
        }
        return RpcStatus::Ok;
    }
};

struct FakeEventSink : bk::core::IEventSink {
    static constexpr size_t kMaxEvents = 32u;
    struct Ev {
        uint16_t id;
        uint8_t len;
        uint8_t data[8];
    };
    Ev evs[kMaxEvents];
    size_t count;

    FakeEventSink() : evs{}, count(0) {}

    void emit(RpcCmd evt, const uint8_t* payload, size_t len) override {
        if (count >= kMaxEvents) return;
        Ev& e = evs[count++];
        std::memset(&e, 0, sizeof(e));
        e.id = bk::core::to_u16(evt);
        size_t n = (len < sizeof(e.data)) ? len : sizeof(e.data);
        e.len = static_cast<uint8_t>(n);
        if (payload != nullptr && n != 0u) std::memcpy(e.data, payload, n);
    }

    size_t count_id(RpcCmd id) const {
        size_t n = 0u;
        for (size_t i = 0; i < count; ++i) {
            if (evs[i].id == bk::core::to_u16(id)) ++n;
        }
        return n;
    }
    const Ev* last() const { return count != 0u ? &evs[count - 1u] : nullptr; }
};

struct FakeCamera : bk::core::ICameraDriver {
    static constexpr size_t kMaxJpeg = 2048u;
    uint8_t jpeg[kMaxJpeg];
    uint32_t jpeg_len;
    uint16_t width;
    uint16_t height;
    uint8_t format;
    bool fail_capture;
    bool fail_param;
    bool fail_reset;
    bool fail_probe;
    bk::core::CameraParam last_param;
    int capture_calls;
    int reset_calls;
    int param_calls;
    int probe_calls;

    FakeCamera()
        : jpeg{},
          jpeg_len(0),
          width(640),
          height(480),
          format(1),
          fail_capture(false),
          fail_param(false),
          fail_reset(false),
          fail_probe(false),
          last_param{},
          capture_calls(0),
          reset_calls(0),
          param_calls(0),
          probe_calls(0) {}

    void set_image(const char* s) {
        std::memset(jpeg, 0, sizeof(jpeg));
        jpeg_len = static_cast<uint32_t>(std::strlen(s));
        if (jpeg_len > sizeof(jpeg)) jpeg_len = static_cast<uint32_t>(sizeof(jpeg));
        std::memcpy(jpeg, s, jpeg_len);
    }
    void set_image_data(const uint8_t* data, uint32_t len) {
        if (len > sizeof(jpeg)) len = static_cast<uint32_t>(sizeof(jpeg));
        if (len != 0u && data != nullptr) std::memcpy(jpeg, data, len);
        jpeg_len = len;
    }
    void init() override {}
    RpcStatus probe(bk::core::CameraInfo& info) override {
        ++probe_calls;
        if (fail_probe) return RpcStatus::CamProbe;
        std::memset(&info, 0, sizeof(info));
        info.chip_id = bk::config::kGc0312ChipId;
        info.i2c_addr = bk::config::kGc0312I2cAddr7;
        info.detected = 1u;
        info.width = width;
        info.height = height;
        info.format = format;
        info.max_frame_bytes = 65536u;
        return RpcStatus::Ok;
    }
    RpcStatus set_param(const bk::core::CameraParam& param) override {
        ++param_calls;
        last_param = param;
        return fail_param ? RpcStatus::BadArg : RpcStatus::Ok;
    }
    RpcStatus capture(const uint8_t*& out_data, uint32_t& out_len,
                      bk::core::CaptureMeta& out_meta) override {
        ++capture_calls;
        if (fail_capture) return RpcStatus::CamCapture;
        out_data = jpeg;
        out_len = jpeg_len;
        std::memset(&out_meta, 0, sizeof(out_meta));
        out_meta.width = width;
        out_meta.height = height;
        out_meta.format = format;
        return RpcStatus::Ok;
    }
    RpcStatus bus_reset() override {
        ++reset_calls;
        return fail_reset ? RpcStatus::I2cTimeout : RpcStatus::Ok;
    }
};

struct FakeTime : bk::core::ITimeSource {
    uint32_t ms;
    uint32_t step;
    FakeTime(uint32_t start, uint32_t increment)
        : ms(start), step(increment) {}
    uint32_t now_ms() override {
        const uint32_t v = ms;
        ms += step;
        return v;
    }
};

struct FakeI2c : bk::core::II2cDriver {
    bool present[128];
    uint8_t reg_values[128];
    uint8_t last_addr;
    uint8_t last_reg;
    uint8_t last_val;
    int probe_calls;
    int read_calls;
    int write_calls;
    bool fail;

    FakeI2c()
        : present{},
          reg_values{},
          last_addr(0),
          last_reg(0),
          last_val(0),
          probe_calls(0),
          read_calls(0),
          write_calls(0),
          fail(false) {}
    void init() override {}
    bool probe(uint8_t addr7) override {
        ++probe_calls;
        return addr7 < 128u && present[addr7];
    }
    bool write_reg(uint8_t addr7, uint8_t reg, uint8_t value) override {
        ++write_calls;
        last_addr = addr7;
        last_reg = reg;
        last_val = value;
        if (fail || addr7 >= 128u || !present[addr7]) return false;
        reg_values[addr7] = value;
        return true;
    }
    bool read_reg(uint8_t addr7, uint8_t reg, uint8_t* value) override {
        ++read_calls;
        last_addr = addr7;
        last_reg = reg;
        if (fail || value == nullptr || addr7 >= 128u || !present[addr7])
            return false;
        *value = reg_values[addr7];
        return true;
    }
};

/* -------------------------------------------------------------- utilities */

static void test_storage_layout() {
    using namespace bk::config;
    CHECK(kFlashTotalSize == 0x00200000u);
    CHECK(kFlashSectorSize == 0x1000u);
    CHECK(kOtaDlBase == 0x00132000u);
    CHECK(kOtaDlSize == 0x000AE000u);
    CHECK(kOtaDlEnd == 0x001E0000u);
    CHECK(kMetaBase == 0x001F8000u);
    CHECK(kMetaEnd == 0x001FC000u);

    CHECK(is_allowed_range(kOtaDlBase, kOtaDlSize));
    CHECK(is_allowed_range(kMetaBase, kMetaEnd - kMetaBase));
    CHECK(is_allowed_range(kCfgSlotAAddr, kFlashSectorSize));
    CHECK(is_allowed_range(kCfgSlotBAddr, kFlashSectorSize));
    CHECK(is_allowed_range(kBootStateAddr, kFlashSectorSize));
    CHECK(is_allowed_range(kCrashRecAddr, kFlashSectorSize));
    CHECK(is_allowed_range(kMetaEnd - 1u, 1u));
    CHECK(bk::storage_layout::is_allowed_range(kOtaDlBase, 16u));

    /* All forbidden partition boundaries. */
    CHECK(!is_allowed_range(0x00000000u, 1u));
    CHECK(!is_allowed_range(0x00000000u, 16u));
    CHECK(!is_allowed_range(kBootloaderEnd - 1u, 1u));
    CHECK(!is_allowed_range(kAppPhysBase, 1u));
    CHECK(!is_allowed_range(kAppPhysBase, 16u));
    CHECK(!is_allowed_range(kAppPhysEnd - 1u, 1u));
    CHECK(!is_allowed_range(kTlvBase, 1u));
    CHECK(!is_allowed_range(kTlvBase, 16u));
    CHECK(!is_allowed_range(kTlvEnd - 1u, 1u));
    CHECK(!is_allowed_range(kSdkNetParamBase, 16u));
    CHECK(!is_allowed_range(kSdkBleBondingBase, 16u));
    CHECK(!is_allowed_range(kEasyFlashBase, 16u));
    CHECK(!is_allowed_range(kEasyFlashEnd - 1u, 1u));
    CHECK(!is_allowed_range(kFlashTotalSize - 1u, 1u));

    /* Out-of-range crossing and degenerate lengths. */
    CHECK(!is_allowed_range(kOtaDlBase, kOtaDlSize + 1u));
    CHECK(!is_allowed_range(kOtaDlEnd - 1u, 2u));
    CHECK(!is_allowed_range(kMetaBase, kMetaEnd - kMetaBase + 1u));
    CHECK(!is_allowed_range(kMetaEnd - 1u, 2u));
    CHECK(!is_allowed_range(kMetaBase - 1u, 2u));
    CHECK(!is_allowed_range(kOtaDlBase, 0u));
    CHECK(!is_allowed_range(kFlashTotalSize, 1u));
    CHECK(!is_allowed_range(0xFFFFFFFFu, 0xFFFFFFFFu));
    std::printf("[OK] storage_layout\n");
}

static void test_crc_sha256() {
    using namespace bk::utils;

    CHECK(crc32(reinterpret_cast<const uint8_t*>("123456789"), 9u) ==
          0xCBF43926u);
    CHECK(crc32(nullptr, 0u) == 0u);
    uint32_t c = crc32_update(kCrc32Init,
                              reinterpret_cast<const uint8_t*>("1234"), 4u);
    c = crc32_update(c, reinterpret_cast<const uint8_t*>("56789"), 5u);
    CHECK(crc32_finalize(c) == 0xCBF43926u);

    CHECK(fnv1a_32(reinterpret_cast<const uint8_t*>("hello"), 5u) ==
          0x4F9F2CABu);
    CHECK(fnv1a_32(nullptr, 0u) == kFnv1aOffsetBasis);

    uint8_t digest[32];
    sha256(nullptr, 0u, digest);
    CHECK(equals_hex(digest, 32u,
                     "e3b0c44298fc1c149afbf4c8996fb924"
                     "27ae41e4649b934ca495991b7852b855"));
    sha256(reinterpret_cast<const uint8_t*>("abc"), 3u, digest);
    CHECK(equals_hex(digest, 32u,
                     "ba7816bf8f01cfea414140de5dae2223"
                     "b00361a396177a9cb410ff61f20015ad"));
    const char* msg56 =
        "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256(reinterpret_cast<const uint8_t*>(msg56), std::strlen(msg56),
           digest);
    CHECK(equals_hex(digest, 32u,
                     "248d6a61d20638b8e5c026930c3e6039"
                     "a33ce45964ff2167f6ecedd419db06c1"));

    /* Million 'a' incremental test. */
    Sha256Ctx ctx;
    sha256_init(ctx);
    uint8_t ablock[64];
    std::memset(ablock, 'a', sizeof(ablock));
    for (int i = 0; i < 15625; ++i) {
        sha256_update(ctx, ablock, sizeof(ablock));
    }
    sha256_final(ctx, digest);
    CHECK(equals_hex(digest, 32u,
                     "cdc76e5c9914fb9281a1c7e284d73e67"
                     "f1809a48a497200e046d39ccc7112cd0"));

    /* RFC 4231 HMAC-SHA256 test cases. */
    uint8_t key[131];
    uint8_t msg[50];
    uint8_t mac[32];

    std::memset(key, 0x0B, 20u);
    hmac_sha256(key, 20u, reinterpret_cast<const uint8_t*>("Hi There"), 8u,
                mac);
    CHECK(equals_hex(mac, 32u,
                     "b0344c61d8db38535ca8afceaf0bf12b"
                     "881dc200c9833da726e9376c2e32cff7"));

    hmac_sha256(reinterpret_cast<const uint8_t*>("Jefe"), 4u,
                reinterpret_cast<const uint8_t*>("what do ya want for nothing?"),
                28u, mac);
    CHECK(equals_hex(mac, 32u,
                     "5bdcc146bf60754e6a042426089575c7"
                     "5a003f089d2739839dec58b964ec3843"));

    std::memset(key, 0xAA, 20u);
    std::memset(msg, 0xDD, 50u);
    hmac_sha256(key, 20u, msg, 50u, mac);
    CHECK(equals_hex(mac, 32u,
                     "773ea91e36800e46854db8ebd09181a7"
                     "2959098b3ef8c122d9635514ced565fe"));

    std::memset(key, 0xAA, 131u);
    const char* long_msg =
        "Test Using Larger Than Block-Size Key - Hash Key First";
    hmac_sha256(key, 131u, reinterpret_cast<const uint8_t*>(long_msg),
                std::strlen(long_msg), mac);
    CHECK(equals_hex(mac, 32u,
                     "60e431591ee0b67f0d8a26aacbf5b77f"
                     "8e0bc6213728c5140546040f0ee37f54"));

    /* hmac_sha256_parts must equal concatenated single-buffer HMAC. */
    const uint8_t* jefe = reinterpret_cast<const uint8_t*>("Jefe");
    const uint8_t* parta = reinterpret_cast<const uint8_t*>("what do ya ");
    const uint8_t* partb =
        reinterpret_cast<const uint8_t*>("want for nothing?");
    uint8_t mac_parts[32];
    hmac_sha256_parts(jefe, 4u, parta, 11u, partb, 17u, mac_parts);
    uint8_t mac_whole[32];
    hmac_sha256(jefe, 4u,
                reinterpret_cast<const uint8_t*>(
                    "what do ya want for nothing?"),
                28u, mac_whole);
    CHECK(std::memcmp(mac_parts, mac_whole, 32u) == 0);
    std::printf("[OK] crc32 / fnv1a / sha256 / hmac-sha256\n");
}

static void test_rpc_codec() {
    using namespace bk::core;
    uint8_t buf[kRpcMaxFrameBytes];
    size_t len = 0;

    /* Exact wire compatibility with field_base/tools/rpc_client.py. */
    CHECK(encode_frame(kRpcTypeReq, to_u16(RpcCmd::Ping), 0u, 7u, nullptr,
                       0u, nullptr, 0u, 0u, buf, sizeof(buf),
                       &len) == RpcStatus::Ok);
    CHECK(len == 20u);
    CHECK(equals_hex(buf, len, "424b01000100000007000000000000004fe1055d"));

    FrameView view{};
    CHECK(decode_frame(buf, len, nullptr, 0u, 0u, &view) == RpcStatus::Ok);
    CHECK(view.type == kRpcTypeReq && view.flags == 0u);
    CHECK(view.cmd == to_u16(RpcCmd::Ping) && view.status == 0u);
    CHECK(view.seq == 7u && view.payload_len == 0u && view.total_len == 20u);
    CHECK(view.auth_tag == nullptr);

    /* Auth frame vector: cmd=0x0102 seq=0x55667788 payload 01 02 03. */
    const uint8_t key[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                             '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    const uint8_t pl[3] = {1u, 2u, 3u};
    const uint32_t nonce = 0x11223344u;
    CHECK(encode_frame(kRpcTypeReq | kRpcFlagAuth, 0x0102u, 0u, 0x55667788u,
                       pl, 3u, key, sizeof(key), nonce, buf, sizeof(buf),
                       &len) == RpcStatus::Ok);
    CHECK(equals_hex(buf, len,
                     "424b0104020100008877665503000000010203"
                     "528238fa1b9d7eeb3dc7b7bea13b761decd674de"));
    uint8_t tag[16];
    CHECK(compute_auth_tag(key, sizeof(key), nonce, buf, 19u, tag) ==
          RpcStatus::Ok);
    CHECK(std::memcmp(tag, buf + 19u, 16u) == 0);
    CHECK(decode_frame(buf, len, key, sizeof(key), nonce, &view) ==
          RpcStatus::Ok);
    CHECK(view.flags == (kRpcTypeReq | kRpcFlagAuth));
    CHECK(view.cmd == 0x0102u && view.seq == 0x55667788u);
    CHECK(view.payload_len == 3u && view.payload[0] == 1u &&
          view.payload[2] == 3u);
    CHECK(view.auth_tag != nullptr &&
          std::memcmp(view.auth_tag, tag, 16u) == 0);
    CHECK(decode_frame(buf, len, key, sizeof(key), nonce ^ 1u, &view) ==
          RpcStatus::AuthFail);
    uint8_t wrong_key[16];
    std::memcpy(wrong_key, key, sizeof(key));
    wrong_key[0] ^= 0xFFu;
    CHECK(decode_frame(buf, len, wrong_key, sizeof(wrong_key), nonce,
                       &view) == RpcStatus::AuthFail);
    CHECK(decode_frame(buf, len, nullptr, 0u, nonce, &view) ==
          RpcStatus::AuthRequired);

    /* Frame error paths. */
    uint8_t bad[kRpcMaxFrameBytes];
    CHECK(encode_frame(kRpcTypeReq, to_u16(RpcCmd::Ping), 0u, 1u, nullptr,
                       0u, nullptr, 0u, 0u, bad, sizeof(bad), &len) ==
          RpcStatus::Ok);
    bad[len - 1u] ^= 0x01u;
    CHECK(decode_frame(bad, len, nullptr, 0u, 0u, &view) ==
          RpcStatus::BadCrc);
    std::memcpy(bad, buf, 20u);
    CHECK(decode_frame(buf, 19u, nullptr, 0u, 0u, &view) ==
          RpcStatus::BadLen);
    bad[0] = 0x41u;
    CHECK(decode_frame(bad, 20u, nullptr, 0u, 0u, &view) ==
          RpcStatus::BadVer);
    std::memcpy(bad, buf, 20u);
    bad[2] = 0x02u;
    CHECK(decode_frame(bad, 20u, nullptr, 0u, 0u, &view) ==
          RpcStatus::BadVer);
    std::memcpy(bad, buf, 20u);
    bad[14] = 0x01u;
    bk::utils::wr32_le(bad + 16u, bk::utils::crc32(bad, 16u));
    CHECK(decode_frame(bad, 20u, nullptr, 0u, 0u, &view) ==
          RpcStatus::BadArg);
    CHECK(encode_frame(kRpcTypeReq, 1u, 5u, 1u, nullptr, 0u, nullptr, 0u, 0u,
                       buf, sizeof(buf), &len) == RpcStatus::BadArg);
    CHECK(encode_frame(kRpcTypeResp, 1u, 5u, 1u, nullptr, 0u, nullptr, 0u, 0u,
                       buf, sizeof(buf), &len) == RpcStatus::Ok);
    CHECK(decode_frame(buf, len, nullptr, 0u, 0u, &view) == RpcStatus::Ok);
    CHECK(view.type == kRpcTypeResp && view.status == 5u);
    CHECK(encode_frame(kRpcTypeReq | kRpcFlagAuth, 1u, 0u, 1u, nullptr, 0u,
                       nullptr, 0u, 0u, buf, sizeof(buf), &len) ==
          RpcStatus::AuthRequired);
    CHECK(encode_frame(kRpcTypeReq, 1u, 0u, 1u, nullptr, 0u, nullptr, 0u, 0u,
                       buf, kRpcHeaderBytes, &len) == RpcStatus::BadLen);
    CHECK(encode_frame(kRpcTypeReq, 1u, 0u, 1u, g_big, 1025u, nullptr, 0u, 0u,
                       buf, sizeof(buf), &len) == RpcStatus::BadLen);

    /* DATA_CHUNK payload + framed vector. */
    uint8_t chunk_pl[kRpcChunkHeaderBytes + 4u];
    uint16_t chunk_pl_len = 0;
    const uint8_t chunk_data[4] = {'A', 'B', 'C', 'D'};
    CHECK(encode_chunk_payload(0xCAFEBABEu, 0x100u, 0x20u, kRpcChunkFlagSof,
                               chunk_data, 4u, chunk_pl, sizeof(chunk_pl),
                               &chunk_pl_len) == RpcStatus::Ok);
    CHECK(chunk_pl_len == 20u);
    CHECK(encode_frame(kRpcTypeChunk, 0x0202u, 0u, 0x55667789u, chunk_pl,
                       chunk_pl_len, nullptr, 0u, 0u, buf, sizeof(buf),
                       &len) == RpcStatus::Ok);
    CHECK(equals_hex(buf, len,
                     "424b0103020200008977665514000000bebafeca00010000"
                     "2000000004000100414243443f675929"));
    CHECK(decode_frame(buf, len, nullptr, 0u, 0u, &view) == RpcStatus::Ok);
    CHECK(view.type == kRpcTypeChunk && view.cmd == 0x0202u);
    ChunkView cv{};
    CHECK(decode_chunk_payload(view.payload, view.payload_len, &cv) ==
          RpcStatus::Ok);
    CHECK(cv.stream_id == 0xCAFEBABEu && cv.total_len == 0x100u);
    CHECK(cv.offset == 0x20u && cv.chunk_len == 4u);
    CHECK(cv.chunk_flags == kRpcChunkFlagSof && cv.reserved == 0u);
    CHECK(std::memcmp(cv.data, chunk_data, 4u) == 0);

    uint8_t bad_pl[20];
    std::memcpy(bad_pl, chunk_pl, sizeof(bad_pl));
    bad_pl[12] = 3u;
    CHECK(decode_chunk_payload(bad_pl, 20u, &cv) == RpcStatus::BadLen);
    std::memcpy(bad_pl, chunk_pl, sizeof(bad_pl));
    bad_pl[14] = 0x08u;
    CHECK(decode_chunk_payload(bad_pl, 20u, &cv) == RpcStatus::BadArg);
    std::memcpy(bad_pl, chunk_pl, sizeof(bad_pl));
    bad_pl[15] = 0x01u;
    CHECK(decode_chunk_payload(bad_pl, 20u, &cv) == RpcStatus::BadArg);
    CHECK(decode_chunk_payload(chunk_pl, 15u, &cv) == RpcStatus::BadLen);
    CHECK(encode_chunk_payload(1u, 1u, 0u, 0x08u, chunk_data, 4u, chunk_pl,
                               sizeof(chunk_pl), &chunk_pl_len) ==
          RpcStatus::BadArg);
    static uint8_t chunk_big[kRpcChunkHeaderBytes + 1009u];
    CHECK(encode_chunk_payload(1u, 1u, 0u, 0u, g_big, 1009u, chunk_big,
                               sizeof(chunk_big), &chunk_pl_len) ==
          RpcStatus::BadLen);
    CHECK(encode_chunk_payload(1u, 1u, 0u, 0u, g_big, 1008u, chunk_big,
                               sizeof(chunk_big), &chunk_pl_len) ==
          RpcStatus::Ok);
    CHECK(chunk_pl_len == 1024u);
    std::printf("[OK] rpc_codec encode/decode/auth/chunk\n");
}

static void test_config_service() {
    flash_erase_all();
    FakeFlash flash(g_flash, sizeof(g_flash));
    bk::services::ConfigService cfg;
    cfg.init(&flash);
    CHECK(!cfg.loaded_from_flash());
    CHECK(cfg.active_slot() == -1);
    CHECK(cfg.load() == RpcStatus::Ok);
    CHECK(!cfg.loaded_from_flash());
    const bk::core::DeviceConfig& d = cfg.config();
    CHECK(d.magic[0] == 'C' && d.magic[1] == 'F' && d.magic[2] == 'G' &&
          d.magic[3] == '2');
    CHECK(d.version == 2u);
    CHECK(d.uart_baud == 115200u && d.rpc_port == 4242u &&
          d.sta_timeout_s == 25u);
    CHECK(d.log_level == 3u && d.uart_mirror == 1u &&
          d.auth_required == 0u && d.auth_key_len == 0u);
    CHECK(d.sta_ssid[0] == '\0' && d.sta_psk[0] == '\0');
    CHECK(std::strcmp(d.device_id, "bkr1-001") == 0);
    CHECK(d.battery_low_mv == 3400u);

    /* Schema validation. */
    bk::core::DeviceConfig bad;
    bk::services::ConfigService::defaults(bad);
    bad.auth_required = 2u;
    uint8_t raw[sizeof(bk::core::DeviceConfig)];
    size_t raw_len = 0;
    CHECK(bk::services::ConfigService::serialize(bad, raw, sizeof(raw),
                                                 raw_len) ==
          RpcStatus::BadArg);
    bad.auth_required = 0u;
    CHECK(bk::services::ConfigService::serialize(bad, raw, sizeof(raw),
                                                 raw_len) == RpcStatus::Ok);
    CHECK(raw_len == sizeof(bk::core::DeviceConfig));
    bk::core::DeviceConfig parsed;
    CHECK(bk::services::ConfigService::deserialize(raw, raw_len, parsed) ==
          RpcStatus::Ok);
    CHECK(std::memcmp(&parsed, raw, sizeof(parsed)) == 0);
    raw[10] ^= 0xFFu;
    CHECK(bk::services::ConfigService::deserialize(raw, raw_len, parsed) ==
          RpcStatus::BadCrc);
    CHECK(bk::services::ConfigService::deserialize(raw, 10u, parsed) ==
          RpcStatus::BadLen);

    const uint8_t one_invalid = 2u;
    CHECK(cfg.set_param(ConfigKey::AuthRequired, &one_invalid, 1u) ==
          RpcStatus::BadArg);
    const uint8_t loglvl = 2u;
    CHECK(cfg.set_param(ConfigKey::LogLevel, &loglvl, 1u) == RpcStatus::Ok);

    /* Valid updates incl. secrets and battery threshold. */
    CHECK(cfg.set_param(ConfigKey::StaSsid,
                        reinterpret_cast<const uint8_t*>("TestAP"), 6u) ==
          RpcStatus::Ok);
    CHECK(cfg.set_param(ConfigKey::StaPsk,
                        reinterpret_cast<const uint8_t*>("secret123"), 9u) ==
          RpcStatus::Ok);
    const uint8_t auth_key[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                                  '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    CHECK(cfg.set_param(ConfigKey::AuthKey, auth_key, sizeof(auth_key)) ==
          RpcStatus::Ok);
    const uint8_t auth_req = 1u;
    CHECK(cfg.set_param(ConfigKey::AuthRequired, &auth_req, 1u) ==
          RpcStatus::Ok);
    uint8_t mv_le[2];
    bk::utils::wr16_le(mv_le, 3500u);
    CHECK(cfg.set_param(ConfigKey::BatteryLowMv, mv_le, 2u) ==
          RpcStatus::Ok);
    CHECK(cfg.set_param(ConfigKey::AuthKey, auth_key, 5u) ==
          RpcStatus::BadLen);

    /* Readback + secret redaction. */
    uint8_t out[64];
    size_t out_len = 0;
    std::memset(out, 0xCC, sizeof(out));
    CHECK(cfg.get_param(ConfigKey::StaSsid, out, sizeof(out), out_len) ==
          RpcStatus::Ok);
    CHECK(out_len == 6u &&
          std::memcmp(out, "TestAP", 6u) == 0);
    std::memset(out, 0xCC, sizeof(out));
    out_len = 99u;
    CHECK(cfg.get_param(ConfigKey::AuthKey, out, sizeof(out), out_len) ==
          RpcStatus::AuthFail);
    CHECK(out_len == 0u && out[0] == 0xCCu);
    CHECK(cfg.get_param(ConfigKey::StaPsk, out, sizeof(out), out_len) ==
          RpcStatus::AuthFail);
    CHECK(cfg.get_param(ConfigKey::SoftApPsk, out, sizeof(out), out_len) ==
          RpcStatus::AuthFail);
    CHECK(cfg.get_param(ConfigKey::BatteryLowMv, out, sizeof(out), out_len) ==
          RpcStatus::Ok);
    CHECK(out_len == 2u && bk::utils::rd16_le(out) == 3500u);
    std::memset(out, 0, sizeof(out));
    CHECK(cfg.get_param(ConfigKey::RpcPort, out, sizeof(out), out_len) ==
          RpcStatus::Ok);
    CHECK(out_len == 2u && bk::utils::rd16_le(out) == 4242u);

    /* A/B persistence + newest-seq selection. */
    CHECK(cfg.save() == RpcStatus::Ok);
    CHECK(cfg.active_slot() == 0 && cfg.loaded_from_flash());
    CHECK(cfg.config().seq == 1u);
    CHECK(std::memcmp(g_flash + bk::config::kCfgSlotAAddr, "CFG2", 4u) == 0);

    bk::services::ConfigService cfg2;
    cfg2.init(&flash);
    CHECK(cfg2.load() == RpcStatus::Ok && cfg2.loaded_from_flash());
    CHECK(cfg2.active_slot() == 0);
    CHECK(cfg2.config().seq == 1u);
    CHECK(std::strcmp(cfg2.config().sta_ssid, "TestAP") == 0);
    CHECK(std::strcmp(cfg2.config().sta_psk, "secret123") == 0);
    CHECK(cfg2.config().auth_key_len == 16u);
    CHECK(std::memcmp(cfg2.config().auth_key, auth_key, 16u) == 0);
    CHECK(cfg2.config().auth_required == 1u);
    CHECK(cfg2.config().battery_low_mv == 3500u);

    CHECK(cfg.set_param(ConfigKey::StaSsid,
                        reinterpret_cast<const uint8_t*>("SecondAP"), 8u) ==
          RpcStatus::Ok);
    CHECK(cfg.save() == RpcStatus::Ok);
    CHECK(cfg.active_slot() == 1 && cfg.config().seq == 2u);
    CHECK(cfg.set_param(ConfigKey::StaSsid,
                        reinterpret_cast<const uint8_t*>("NewAP"), 5u) ==
          RpcStatus::Ok);
    CHECK(cfg.save() == RpcStatus::Ok);
    CHECK(cfg.active_slot() == 0 && cfg.config().seq == 3u);

    bk::services::ConfigService cfg3;
    cfg3.init(&flash);
    CHECK(cfg3.load() == RpcStatus::Ok && cfg3.loaded_from_flash());
    CHECK(cfg3.active_slot() == 0 && cfg3.config().seq == 3u);
    CHECK(std::strcmp(cfg3.config().sta_ssid, "NewAP") == 0);

    /* Corrupt active slot A -> fallback to slot B (seq 2). */
    g_flash[bk::config::kCfgSlotAAddr + 20u] ^= 0xFFu;
    bk::services::ConfigService cfg4;
    cfg4.init(&flash);
    CHECK(cfg4.load() == RpcStatus::Ok && cfg4.loaded_from_flash());
    CHECK(cfg4.active_slot() == 1 && cfg4.config().seq == 2u);
    CHECK(std::strcmp(cfg4.config().sta_ssid, "SecondAP") == 0);

    /* Corrupt both slots -> defaults. */
    g_flash[bk::config::kCfgSlotBAddr + 20u] ^= 0xFFu;
    bk::services::ConfigService cfg5;
    cfg5.init(&flash);
    CHECK(cfg5.load() == RpcStatus::Ok && !cfg5.loaded_from_flash());
    CHECK(cfg5.active_slot() == -1 && cfg5.config().seq == 0u);
    CHECK(cfg5.config().sta_ssid[0] == '\0');
    CHECK(cfg5.config().battery_low_mv == 3400u);
    std::printf("[OK] ConfigService A/B persistence, fallback, redaction\n");
}

static void test_boot_guard() {
    flash_erase_all();
    FakeFlash flash(g_flash, sizeof(g_flash));
    bk::services::BootGuardService bg;
    bg.init(&flash);

    CHECK(bg.early_init(false, 1u, false) == RpcStatus::Ok);
    CHECK(!bg.is_safe_mode() && bg.state().fail_cnt == 1u);
    CHECK(bg.state().magic == bk::core::kBootStateMagic &&
          bg.state().ver == bk::core::kBootStateVersion);
    CHECK(bg.early_init(false, 1u, false) == RpcStatus::Ok);
    CHECK(!bg.is_safe_mode() && bg.state().fail_cnt == 2u);
    CHECK(bg.early_init(false, 1u, false) == RpcStatus::Ok);
    CHECK(bg.is_safe_mode() && bg.state().fail_cnt == 3u);
    CHECK((bg.state().safe_mode_flags & bk::core::kSafeFlagFailCnt) != 0u);
    CHECK(bg.confirm_healthy() == RpcStatus::Ok);
    CHECK(bg.state().fail_cnt == 0u);
    CHECK(bg.is_safe_mode());

    CHECK(bg.set_ota_pending("0.2.1") == RpcStatus::Ok);
    CHECK(bg.state().ota_state == bk::core::BootOtaState::PendingConfirm);
    CHECK(std::strcmp(bg.state().pending_ver, "0.2.1") == 0);
    CHECK(bg.state().fail_cnt == 0u);
    CHECK(bg.confirm_healthy() == RpcStatus::Ok);
    CHECK(bg.state().ota_state == bk::core::BootOtaState::Confirmed);
    CHECK(bg.confirm_healthy() == RpcStatus::Ok);

    CHECK(bg.early_init(true, 2u, false) == RpcStatus::Ok);
    CHECK(bg.is_safe_mode());
    CHECK((bg.state().safe_mode_flags & bk::core::kSafeFlagGpio12) != 0u);

    /* Fresh state on blank flash: crash flag does not force safe mode. */
    flash_erase_all();
    bk::services::BootGuardService bg_crash;
    bg_crash.init(&flash);
    CHECK(bg_crash.early_init(false, 0x10u, true) == RpcStatus::Ok);
    CHECK(!bg_crash.is_safe_mode());
    CHECK((bg_crash.state().safe_mode_flags & bk::core::kSafeFlagCrash) != 0u);
    CHECK(bg_crash.state().fail_cnt == 1u);

    /* Persistence across instances. */
    CHECK(bg_crash.early_init(false, 0u, false) == RpcStatus::Ok);
    CHECK(bg_crash.state().fail_cnt == 2u);
    CHECK(bg_crash.early_init(false, 0u, false) == RpcStatus::Ok);
    CHECK(bg_crash.state().fail_cnt == 3u && bg_crash.is_safe_mode());
    bk::services::BootGuardService bg2;
    bg2.init(&flash);
    CHECK(bg2.early_init(false, 0u, false) == RpcStatus::Ok);
    CHECK(bg2.state().fail_cnt == 4u && bg2.is_safe_mode());

    /* Corrupted boot state record falls back to defaults. */
    g_flash[bk::config::kBootStateAddr + 12u] ^= 0xFFu;
    bk::services::BootGuardService bg3;
    bg3.init(&flash);
    CHECK(bg3.early_init(false, 0x55u, false) == RpcStatus::Ok);
    CHECK(bg3.state().fail_cnt == 1u && !bg3.is_safe_mode());
    CHECK(bg3.state().last_reset_reason == 0x55u);
    std::printf("[OK] BootGuardService fail counter / safe mode / OTA confirm\n");
}

static void test_log_service() {
    bk::services::LogService log;
    log.init(bk::core::LogLevel::Info, false);
    CHECK(log.capacity() == bk::config::kLogRingSize);
    CHECK(log.level() == bk::core::LogLevel::Info);
    CHECK(!log.uart_mirror());

    const uint8_t skip[4] = {'s', 'k', 'i', 'p'};
    log.log_raw(bk::core::LogLevel::Debug, skip, sizeof(skip));
    CHECK(log.used() == 0u && log.dropped() == 4u);

    const uint8_t hello[6] = {'h', 'e', 'l', 'l', 'o', ' '};
    const uint8_t world[5] = {'w', 'o', 'r', 'l', 'd'};
    log.log_raw(bk::core::LogLevel::Info, hello, sizeof(hello));
    log.log_raw(bk::core::LogLevel::Info, world, sizeof(world));
    CHECK(log.used() == 11u && log.dropped() == 4u);

    uint8_t out[128];
    size_t total = 0;
    size_t n = log.read_slice(0u, out, sizeof(out), &total);
    CHECK(n == 11u && total == 11u);
    CHECK(std::memcmp(out, "hello world", 11u) == 0);
    n = log.read_slice(6u, out, sizeof(out), &total);
    CHECK(n == 5u && std::memcmp(out, "world", 5u) == 0);
    n = log.read_slice(11u, out, sizeof(out), &total);
    CHECK(n == 0u && total == 11u);
    n = log.read_slice(3u, out, 4u, &total);
    CHECK(n == 4u && std::memcmp(out, "lo w", 4u) == 0);

    log.printf(bk::core::LogLevel::Info, "n=%d", 42);
    CHECK(log.used() == 15u);
    n = log.read_slice(11u, out, sizeof(out), &total);
    CHECK(n == 4u && std::memcmp(out, "n=42", 4u) == 0);

    /* Ring wrap-around by overwrite-oldest. */
    log.reset();
    CHECK(log.used() == 0u && log.dropped() == 0u);
    static const char pattern_str[] = "0123456789ABCDEF0123456789ABCDEF";
    const uint8_t* pattern = reinterpret_cast<const uint8_t*>(pattern_str);
    const size_t pattern_len = std::strlen(pattern_str);
    CHECK(pattern_len == 32u);
    for (int i = 0; i < 300; ++i) {
        log.log_raw(bk::core::LogLevel::Info, pattern, pattern_len);
    }
    CHECK(log.used() == bk::config::kLogRingSize);
    CHECK(log.dropped() == 300u * 32u - bk::config::kLogRingSize);
    n = log.read_slice(bk::config::kLogRingSize - 8u, out, sizeof(out), &total);
    CHECK(total == bk::config::kLogRingSize && n == 8u);
    CHECK(std::memcmp(out, "89ABCDEF", 8u) == 0);

    log.set_level(bk::core::LogLevel::Debug);
    log.reset();
    log.log_raw(bk::core::LogLevel::Debug, world, sizeof(world));
    CHECK(log.used() == 5u && log.dropped() == 0u);
    log.set_level(static_cast<bk::core::LogLevel>(9u));
    CHECK(log.level() == bk::core::LogLevel::Debug);
    log.set_level(bk::core::LogLevel::Off);
    log.log_raw(bk::core::LogLevel::Error, world, sizeof(world));
    CHECK(log.dropped() == 5u); /* ring dropped 0 + filtered 5 */
    std::printf("[OK] LogService ring wrap / slice / filtering\n");
}

static int g_pending_calls = 0;
static char g_pending_ver[24];

static RpcStatus record_pending(void* ctx, const char* version) {
    (void)ctx;
    ++g_pending_calls;
    std::memset(g_pending_ver, 0, sizeof(g_pending_ver));
    if (version != nullptr) {
        copy_fixed(g_pending_ver, sizeof(g_pending_ver), version);
    }
    return RpcStatus::Ok;
}

static uint32_t build_rbl(uint8_t* out, size_t out_cap, const uint8_t* payload,
                          uint32_t payload_len, const char* ver,
                          uint16_t algo = bk::core::kRblAlgoGzipPlain) {
    bk::core::RblHeader h{};
    h.magic[0] = 'R';
    h.magic[1] = 'B';
    h.magic[2] = 'L';
    h.magic[3] = '\0';
    h.algo = algo;
    h.pad = 0u;
    h.timestamp = 0x12345678u;
    copy_fixed(h.part_name, sizeof(h.part_name), "app");
    copy_fixed(h.fw_ver, sizeof(h.fw_ver), ver);
    copy_fixed(h.prod_code, sizeof(h.prod_code), "LX-A9-0312-NL");
    h.pkg_crc = bk::utils::crc32(payload, payload_len);
    h.hash = bk::utils::fnv1a_32(payload, payload_len);
    h.size_raw = 4096u;
    h.size_pkg = payload_len;
    h.hdr_crc = bk::utils::crc32(
        reinterpret_cast<const uint8_t*>(&h),
        offsetof(bk::core::RblHeader, hdr_crc));
    const size_t total = sizeof(h) + payload_len;
    if (total <= out_cap) {
        std::memcpy(out, &h, sizeof(h));
        std::memcpy(out + sizeof(h), payload, payload_len);
    }
    return static_cast<uint32_t>(total);
}

static void test_ota_service() {
    for (uint32_t i = 0; i < sizeof(g_payload); ++i) {
        g_payload[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
    }
    const uint32_t payload_len = sizeof(g_payload);
    const uint32_t total = build_rbl(g_rbl, sizeof(g_rbl), g_payload,
                                     payload_len, "0.2.1");
    CHECK(total == 96u + payload_len);

    bk::core::RblHeader hdr{};
    CHECK(bk::services::OtaService::validate_header(g_rbl, &hdr) ==
          RpcStatus::Ok);
    CHECK(std::strcmp(hdr.fw_ver, "0.2.1") == 0);
    CHECK(hdr.algo == bk::core::kRblAlgoGzipPlain);
    CHECK(hdr.pkg_crc == bk::utils::crc32(g_payload, payload_len));

    /* Reject algo=0x0100 even with valid hdr_crc. */
    bk::core::RblHeader bad_hdr;
    std::memcpy(&bad_hdr, g_rbl, sizeof(bad_hdr));
    bad_hdr.algo = 0x0100u;
    bad_hdr.hdr_crc = bk::utils::crc32(
        reinterpret_cast<const uint8_t*>(&bad_hdr),
        offsetof(bk::core::RblHeader, hdr_crc));
    CHECK(bk::services::OtaService::validate_header(
              reinterpret_cast<const uint8_t*>(&bad_hdr), nullptr) !=
          RpcStatus::Ok);
    bad_hdr.algo = bk::core::kRblAlgoGzipPlain;
    bad_hdr.hdr_crc ^= 1u;
    CHECK(bk::services::OtaService::validate_header(
              reinterpret_cast<const uint8_t*>(&bad_hdr), nullptr) !=
          RpcStatus::Ok);
    CHECK(bk::services::OtaService::validate_header(nullptr, nullptr) ==
          RpcStatus::BadArg);

    flash_erase_all();
    FakeFlash flash(g_flash, sizeof(g_flash));
    bk::services::OtaService ota;
    g_pending_calls = 0;
    std::memset(g_pending_ver, 0, sizeof(g_pending_ver));
    ota.init(&flash, record_pending, nullptr);

    CHECK(ota.begin(bk::config::kOtaDlSize + 1u, nullptr) ==
          RpcStatus::OtaTooLarge);
    CHECK(ota.begin(50u, nullptr) == RpcStatus::OtaTooLarge);
    CHECK(ota.write_chunk(0u, g_rbl, 16u) == RpcStatus::BadArg);

    CHECK(ota.begin(total, nullptr) == RpcStatus::Ok);
    bk::core::OtaStatus st{};
    ota.get_status(st);
    CHECK(st.state == bk::core::OtaState::Receiving && st.total_len == total);
    CHECK(ota.status().state == bk::core::OtaState::Receiving);

    for (uint32_t off = 0u; off < total;) {
        const uint32_t remain = total - off;
        const uint16_t step =
            static_cast<uint16_t>(remain > 512u ? 512u : remain);
        CHECK(ota.write_chunk(off, g_rbl + off, step) == RpcStatus::Ok);
        off += step;
    }
    ota.get_status(st);
    CHECK(st.bytes_written == total);

    /* CRITICAL: RBL header MUST still be 0xFF in flash before commit(). */
    for (size_t i = 0; i < 96u; ++i) {
        CHECK(g_flash[bk::config::kOtaDlBase + i] == 0xFFu);
    }
    CHECK(std::memcmp(g_flash + bk::config::kOtaDlBase + 96u,
                      g_rbl + 96u, payload_len) == 0);

    CHECK(ota.write_chunk(total - 1u, g_rbl, 2u) == RpcStatus::BadLen);
    char ver[24];
    std::memset(ver, 0, sizeof(ver));
    CHECK(ota.commit(ver) == RpcStatus::Ok);
    CHECK(std::strcmp(ver, "0.2.1") == 0);
    CHECK(std::memcmp(g_flash + bk::config::kOtaDlBase, g_rbl, total) == 0);
    CHECK(g_pending_calls == 1);
    CHECK(std::strcmp(g_pending_ver, "0.2.1") == 0);
    ota.get_status(st);
    CHECK(st.state == bk::core::OtaState::Verified && st.last_err == 0u);
    CHECK(std::strcmp(st.pending_ver, "0.2.1") == 0);
    CHECK(ota.commit(ver) == RpcStatus::BadArg);

    /* Abort erases the download header sector. */
    CHECK(ota.begin(total, nullptr) == RpcStatus::Ok);
    CHECK(ota.write_chunk(0u, g_rbl, 96u) == RpcStatus::Ok);
    CHECK(g_flash[bk::config::kOtaDlBase] == 0xFFu);
    CHECK(ota.abort() == RpcStatus::Ok);
    CHECK(g_flash[bk::config::kOtaDlBase] == 0xFFu);

    /* Bad pkg_crc: valid header + corrupted payload -> reject, no header. */
    flash_erase_all();
    std::memcpy(g_bad_rbl, g_rbl, total);
    g_bad_rbl[96u + 10u] ^= 0xFFu;
    CHECK(ota.begin(total, nullptr) == RpcStatus::Ok);
    for (uint32_t off = 0u; off < total;) {
        const uint32_t remain = total - off;
        const uint16_t step =
            static_cast<uint16_t>(remain > 512u ? 512u : remain);
        CHECK(ota.write_chunk(off, g_bad_rbl + off, step) == RpcStatus::Ok);
        off += step;
    }
    CHECK(ota.commit(ver) == RpcStatus::OtaVerify);
    ota.get_status(st);
    CHECK(st.state == bk::core::OtaState::Error && st.last_err == 8u);
    for (size_t i = 0; i < 96u; ++i) {
        CHECK(g_flash[bk::config::kOtaDlBase + i] == 0xFFu);
    }

    /* Optional expected SHA-256 mismatch -> reject, no header. */
    flash_erase_all();
    uint8_t bad_sha[32];
    std::memset(bad_sha, 0xAA, sizeof(bad_sha));
    CHECK(ota.begin(total, bad_sha) == RpcStatus::Ok);
    for (uint32_t off = 0u; off < total;) {
        const uint32_t remain = total - off;
        const uint16_t step =
            static_cast<uint16_t>(remain > 512u ? 512u : remain);
        CHECK(ota.write_chunk(off, g_rbl + off, step) == RpcStatus::Ok);
        off += step;
    }
    CHECK(ota.commit(ver) == RpcStatus::OtaVerify);
    ota.get_status(st);
    CHECK(st.state == bk::core::OtaState::Error && st.last_err == 11u);
    for (size_t i = 0; i < 96u; ++i) {
        CHECK(g_flash[bk::config::kOtaDlBase + i] == 0xFFu);
    }

    /* Correct full-package SHA-256 succeeds. */
    flash_erase_all();
    uint8_t good_sha[32];
    bk::utils::sha256(g_rbl, total, good_sha);
    CHECK(ota.begin(total, good_sha) == RpcStatus::Ok);
    for (uint32_t off = 0u; off < total;) {
        const uint32_t remain = total - off;
        const uint16_t step =
            static_cast<uint16_t>(remain > 512u ? 512u : remain);
        CHECK(ota.write_chunk(off, g_rbl + off, step) == RpcStatus::Ok);
        off += step;
    }
    CHECK(ota.commit(ver) == RpcStatus::Ok);
    CHECK(std::memcmp(g_flash + bk::config::kOtaDlBase, g_rbl, total) == 0);

    /* install_from_storage(): streams /ota/update.rbl in 512 B chunks. */
    flash_erase_all();
    FakeStorage storage;
    storage.set_file(bk::config::kOtaUpdatePath, g_rbl, total);
    bk::services::OtaService ota2;
    ota2.init(&flash, nullptr, nullptr);
    char ver2[24];
    std::memset(ver2, 0, sizeof(ver2));
    CHECK(ota2.install_from_storage(storage, bk::config::kOtaUpdatePath,
                                    ver2) == RpcStatus::Ok);
    CHECK(std::strcmp(ver2, "0.2.1") == 0);
    CHECK(std::memcmp(g_flash + bk::config::kOtaDlBase, g_rbl, total) == 0);
    CHECK(storage.read_calls == 3);
    ota2.get_status(st);
    CHECK(st.state == bk::core::OtaState::Verified);

    storage.mounted = false;
    CHECK(ota2.install_from_storage(storage, bk::config::kOtaUpdatePath,
                                    ver2) == RpcStatus::NoCard);
    storage.mounted = true;
    CHECK(ota2.install_from_storage(storage, "/ota/missing.rbl", ver2) ==
          RpcStatus::Fs);
    std::printf("[OK] OtaService streaming 0x0101 + install_from_storage\n");
}

static void test_auth_service() {
    const uint8_t key[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                             '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    FakeTime time(1000u, 17u);
    bk::services::AuthService auth;
    auth.init(key, sizeof(key), &time);
    CHECK(auth.has_key());
    CHECK(!auth.is_authenticated());
    const uint32_t n1 = auth.generate_nonce();
    const uint32_t n2 = auth.generate_nonce();
    CHECK(n1 != 0u && n2 != 0u && n1 != n2);
    CHECK(auth.session_nonce() == n2);
    CHECK(!auth.is_authenticated());

    /* Valid AUTH_LOGIN frame carrying tag over nonce n2. */
    uint8_t frame[bk::core::kRpcMaxFrameBytes];
    size_t flen = 0;
    CHECK(bk::core::encode_frame(
              bk::core::kRpcTypeReq | bk::core::kRpcFlagAuth,
              bk::core::to_u16(RpcCmd::AuthLogin), 0u, 1u, nullptr, 0u, key,
              sizeof(key), n2, frame, sizeof(frame), &flen) == RpcStatus::Ok);
    bk::core::FrameView view{};
    CHECK(bk::core::decode_frame(frame, flen, key, sizeof(key), n2, &view) ==
          RpcStatus::Ok);
    CHECK(auth.login(frame, view) == RpcStatus::Ok);
    CHECK(auth.is_authenticated());
    CHECK(auth.last_auth_seq() == 1u);
    CHECK(auth.session_token() != 0u);

    /* Frame tagged with stale nonce n1 -> AuthFail. */
    size_t flen2 = 0;
    uint8_t frame2[bk::core::kRpcMaxFrameBytes];
    CHECK(bk::core::encode_frame(
              bk::core::kRpcTypeReq | bk::core::kRpcFlagAuth,
              bk::core::to_u16(RpcCmd::AuthLogin), 0u, 1u, nullptr, 0u, key,
              sizeof(key), n1, frame2, sizeof(frame2), &flen2) ==
          RpcStatus::Ok);
    CHECK(bk::core::decode_frame(frame2, flen2, key, sizeof(key), n1,
                                 &view) == RpcStatus::Ok);
    bk::services::AuthService wrong_auth;
    wrong_auth.init(key, sizeof(key));
    wrong_auth.generate_nonce();
    CHECK(wrong_auth.login(frame2, view) == RpcStatus::AuthFail);
    CHECK(!wrong_auth.is_authenticated());

    /* Login without AUTH tag -> AuthRequired. */
    CHECK(bk::core::encode_frame(bk::core::kRpcTypeReq,
                                 bk::core::to_u16(RpcCmd::AuthLogin), 0u, 2u,
                                 nullptr, 0u, nullptr, 0u, 0u, frame2,
                                 sizeof(frame2), &flen2) == RpcStatus::Ok);
    CHECK(bk::core::decode_frame(frame2, flen2, nullptr, 0u, 0u, &view) ==
          RpcStatus::Ok);
    CHECK(auth.login(frame2, view) == RpcStatus::AuthRequired);

    /* No-key session accepts AUTH_LOGIN without tag (legacy behaviour). */
    bk::services::AuthService nokey;
    nokey.init(nullptr, 0u, nullptr);
    CHECK(!nokey.has_key());
    (void)nokey.generate_nonce();
    CHECK(nokey.login(frame2, view) == RpcStatus::Ok);
    CHECK(nokey.is_authenticated());

    /* verify_frame: valid seq, replay reject, out-of-order reject, next ok. */
    const uint8_t payload[2] = {'h', 'i'};
    size_t l5 = 0;
    CHECK(bk::core::encode_frame(
              bk::core::kRpcTypeReq | bk::core::kRpcFlagAuth,
              bk::core::to_u16(RpcCmd::Ping), 0u, 5u, payload, 2u, key,
              sizeof(key), n2, frame, sizeof(frame), &l5) == RpcStatus::Ok);
    CHECK(bk::core::decode_frame(frame, l5, key, sizeof(key), n2, &view) ==
          RpcStatus::Ok);
    CHECK(auth.verify_frame(frame, view, true) == RpcStatus::Ok);
    CHECK(auth.last_auth_seq() == 5u);
    CHECK(auth.verify_frame(frame, view, true) == RpcStatus::AuthFail);

    size_t l4 = 0;
    CHECK(bk::core::encode_frame(
              bk::core::kRpcTypeReq | bk::core::kRpcFlagAuth,
              bk::core::to_u16(RpcCmd::Ping), 0u, 4u, nullptr, 0u, key,
              sizeof(key), n2, frame2, sizeof(frame2), &l4) == RpcStatus::Ok);
    CHECK(bk::core::decode_frame(frame2, l4, key, sizeof(key), n2, &view) ==
          RpcStatus::Ok);
    CHECK(auth.verify_frame(frame2, view, true) == RpcStatus::AuthFail);

    size_t l6 = 0;
    CHECK(bk::core::encode_frame(
              bk::core::kRpcTypeReq | bk::core::kRpcFlagAuth,
              bk::core::to_u16(RpcCmd::Ping), 0u, 6u, nullptr, 0u, key,
              sizeof(key), n2, frame2, sizeof(frame2), &l6) == RpcStatus::Ok);
    CHECK(bk::core::decode_frame(frame2, l6, key, sizeof(key), n2, &view) ==
          RpcStatus::Ok);
    CHECK(auth.verify_frame(frame2, view, true) == RpcStatus::Ok);
    CHECK(auth.last_auth_seq() == 6u);

    /* Wrong tag but fresh seq -> AuthFail after tag computation. */
    size_t l8 = 0;
    CHECK(bk::core::encode_frame(
              bk::core::kRpcTypeReq | bk::core::kRpcFlagAuth,
              bk::core::to_u16(RpcCmd::Ping), 0u, 8u, nullptr, 0u, key,
              sizeof(key), n1, frame2, sizeof(frame2), &l8) == RpcStatus::Ok);
    CHECK(bk::core::decode_frame(frame2, l8, key, sizeof(key), n1, &view) ==
          RpcStatus::Ok);
    CHECK(auth.verify_frame(frame2, view, true) == RpcStatus::AuthFail);

    /* No-tag frames: required -> AuthRequired, optional -> Ok. */
    size_t l7 = 0;
    CHECK(bk::core::encode_frame(bk::core::kRpcTypeReq,
                                 bk::core::to_u16(RpcCmd::Ping), 0u, 7u,
                                 nullptr, 0u, nullptr, 0u, 0u, frame2,
                                 sizeof(frame2), &l7) == RpcStatus::Ok);
    CHECK(bk::core::decode_frame(frame2, l7, nullptr, 0u, 0u, &view) ==
          RpcStatus::Ok);
    CHECK(auth.verify_frame(frame2, view, true) == RpcStatus::AuthRequired);
    CHECK(auth.verify_frame(frame2, view, false) == RpcStatus::Ok);

    auth.logout();
    CHECK(!auth.is_authenticated() && auth.last_auth_seq() == 0u &&
          auth.session_token() == 0u);

    /* Dangerous command policy. */
    CHECK(bk::services::AuthService::is_dangerous_cmd(RpcCmd::Reboot));
    CHECK(bk::services::AuthService::is_dangerous_cmd(
        RpcCmd::FactoryReset));
    CHECK(bk::services::AuthService::is_dangerous_cmd(RpcCmd::OtaBegin));
    CHECK(bk::services::AuthService::is_dangerous_cmd(RpcCmd::OtaChunk));
    CHECK(bk::services::AuthService::is_dangerous_cmd(RpcCmd::OtaCommit));
    CHECK(bk::services::AuthService::is_dangerous_cmd(RpcCmd::OtaFromSd));
    CHECK(bk::services::AuthService::is_dangerous_cmd(RpcCmd::CfgSet));
    CHECK(bk::services::AuthService::is_dangerous_cmd(RpcCmd::CfgSave));
    CHECK(bk::services::AuthService::is_dangerous_cmd(RpcCmd::MemPoke));
    CHECK(bk::services::AuthService::is_dangerous_cmd(
        bk::core::to_u16(RpcCmd::OtaFromSd)));
    CHECK(!bk::services::AuthService::is_dangerous_cmd(RpcCmd::Ping));
    CHECK(!bk::services::AuthService::is_dangerous_cmd(RpcCmd::SysInfo));
    CHECK(!bk::services::AuthService::is_dangerous_cmd(RpcCmd::GetNonce));
    CHECK(!bk::services::AuthService::is_dangerous_cmd(RpcCmd::AuthLogin));
    CHECK(!bk::services::AuthService::is_dangerous_cmd(RpcCmd::CfgGet));
    CHECK(!bk::services::AuthService::is_dangerous_cmd(RpcCmd::OtaStatus));
    CHECK(!bk::services::AuthService::is_dangerous_cmd(RpcCmd::OtaAbort));
    CHECK(!bk::services::AuthService::is_dangerous_cmd(RpcCmd::CamCapture));
    CHECK(!bk::services::AuthService::is_dangerous_cmd(RpcCmd::SdInfo));
    std::printf("[OK] AuthService nonce / login / replay / dangerous policy\n");
}

static void test_monitor_service() {
    FakeGpio gpio;
    FakeAdc adc;
    FakeStorage storage;
    storage.mounted = false;
    FakeEventSink sink;
    bk::services::MonitorService mon;
    mon.init(&gpio, &adc, &storage, &sink);

    mon.poll();
    CHECK(sink.count == 0u);
    CHECK(adc.reads == 1 && adc.last_channel == bk::config::kAdcBatteryChannel);
    CHECK(mon.snapshot().key_main == 0u && mon.snapshot().sd_detect == 0u);
    CHECK(!mon.battery_low());

    gpio.levels[bk::config::kPinKeyMain] = 1u;
    mon.poll();
    CHECK(sink.count == 1u);
    CHECK(sink.evs[0].id == bk::core::to_u16(RpcCmd::EvtGpioChange));
    CHECK(sink.evs[0].len == 2u);
    CHECK(sink.evs[0].data[0] == bk::config::kPinKeyMain &&
          sink.evs[0].data[1] == 1u);
    CHECK(mon.snapshot().key_main == 1u);
    mon.poll();
    CHECK(sink.count == 1u);

    /* Three simultaneous edges emit three events in pin order. */
    gpio.levels[bk::config::kPinKeySafeMode] = 1u;
    gpio.levels[bk::config::kPinChargeStatus] = 1u;
    gpio.levels[bk::config::kPinSdDetect] = 1u;
    mon.poll();
    CHECK(sink.count == 4u);
    CHECK(sink.count_id(RpcCmd::EvtGpioChange) == 4u);
    mon.poll();
    CHECK(sink.count == 4u);

    /* SD mount transition events. */
    storage.mounted = true;
    mon.poll();
    CHECK(sink.count == 5u);
    CHECK(sink.last() != nullptr &&
          sink.last()->id == bk::core::to_u16(RpcCmd::EvtSdChange));
    CHECK(sink.last()->len == 2u && sink.last()->data[0] == 1u);
    mon.poll();
    CHECK(sink.count == 5u);
    storage.mounted = false;
    mon.poll();
    CHECK(sink.count == 6u);
    CHECK(sink.last()->id == bk::core::to_u16(RpcCmd::EvtSdChange));
    CHECK(sink.last()->data[0] == 0u);

    /* Battery-low hysteresis (3400 mV threshold, 100 mV release). */
    adc.mv = 3350u;
    mon.poll();
    CHECK(sink.count == 7u);
    CHECK(sink.last()->id == bk::core::to_u16(RpcCmd::EvtBatteryLow));
    CHECK(sink.last()->len == 4u);
    CHECK(bk::utils::rd16_le(sink.last()->data) == 3350u);
    CHECK(sink.last()->data[2] == 1u);
    CHECK(mon.battery_low());

    adc.mv = 3450u;
    mon.poll();
    CHECK(sink.count == 7u && mon.battery_low());
    adc.mv = 3499u;
    mon.poll();
    CHECK(sink.count == 7u && mon.battery_low());
    adc.mv = 3500u;
    mon.poll();
    CHECK(sink.count == 8u);
    CHECK(sink.last()->id == bk::core::to_u16(RpcCmd::EvtBatteryLow));
    CHECK(bk::utils::rd16_le(sink.last()->data) == 3500u);
    CHECK(sink.last()->data[2] == 0u);
    CHECK(!mon.battery_low());

    adc.mv = 3450u;
    mon.poll();
    CHECK(sink.count == 8u && !mon.battery_low());
    adc.mv = 3350u;
    mon.poll();
    CHECK(sink.count == 9u && mon.battery_low());
    adc.valid = false;
    adc.mv = 3000u;
    mon.poll();
    CHECK(sink.count == 9u && mon.battery_low());
    CHECK(sink.count_id(RpcCmd::EvtBatteryLow) == 3u);
    std::printf("[OK] MonitorService GPIO edges / SD change / battery hysteresis\n");
}

static void test_camera_service() {
    FakeCamera cam;
    cam.set_image("JPEGDATA-0123456789");
    FakeStorage storage;
    storage.mounted = true;
    FakeTime time(5000u, 1u);
    bk::services::CameraService svc;
    svc.init(&cam, &storage, &time);

    bk::core::CameraInfo info{};
    CHECK(svc.probe(info) == RpcStatus::Ok);
    CHECK(info.chip_id == bk::config::kGc0312ChipId);
    CHECK(info.i2c_addr == bk::config::kGc0312I2cAddr7);
    CHECK(info.detected == 1u && info.width == 640u && info.height == 480u);
    CHECK(cam.probe_calls == 1);
    cam.fail_probe = true;
    CHECK(svc.probe(info) == RpcStatus::CamProbe);
    cam.fail_probe = false;

    bk::core::CameraParam param{};
    param.brightness = 5u;
    param.contrast = 6u;
    param.saturation = 7u;
    param.exposure = 8u;
    param.gain = 9u;
    param.awb = 1u;
    param.mirror = 1u;
    param.flip = 0u;
    CHECK(svc.set_param(param) == RpcStatus::Ok);
    CHECK(svc.has_param() && svc.stats().param_updates == 1u);
    CHECK(cam.param_calls == 1 && cam.last_param.brightness == 5u &&
          cam.last_param.gain == 9u);
    cam.fail_param = true;
    CHECK(svc.set_param(param) == RpcStatus::BadArg);
    CHECK(svc.stats().param_updates == 1u);
    cam.fail_param = false;

    const uint8_t* data = nullptr;
    uint32_t len = 0;
    bk::core::CaptureMeta meta{};
    CHECK(svc.capture(data, len, &meta) == RpcStatus::Ok);
    CHECK(data == cam.jpeg && len == cam.jpeg_len);
    CHECK(meta.size_bytes == len && meta.width == 640u &&
          meta.height == 480u && meta.format == 1u);
    CHECK(meta.timestamp_ms == 5000u);
    CHECK(meta.crc32 == bk::utils::crc32(cam.jpeg, len));
    CHECK(svc.stats().captures == 1u && svc.stats().capture_errors == 0u);

    /* capture_to_sd with explicit path. */
    bk::core::CaptureMeta sd_meta{};
    CHECK(svc.capture_to_sd("/DCIM/test.jpg", &sd_meta) == RpcStatus::Ok);
    CHECK(std::strcmp(sd_meta.path, "/DCIM/test.jpg") == 0);
    CHECK(storage.write_calls == 1);
    CHECK(std::strcmp(storage.written_path, "/DCIM/test.jpg") == 0);
    CHECK(storage.written_len == cam.jpeg_len &&
          std::memcmp(storage.written, cam.jpeg, cam.jpeg_len) == 0);
    CHECK(svc.stats().captures == 2u && svc.stats().sd_writes == 1u);
    CHECK(meta.timestamp_ms == 5000u);

    /* Auto-generated path. */
    bk::core::CaptureMeta auto_meta{};
    CHECK(svc.capture_to_sd(nullptr, &auto_meta) == RpcStatus::Ok);
    CHECK(std::strcmp(auto_meta.path, "/DCIM/CAP0003.JPG") == 0);
    CHECK(svc.stats().captures == 3u && svc.stats().sd_writes == 2u);

    /* Driver capture failure increments capture_errors. */
    cam.fail_capture = true;
    data = nullptr;
    CHECK(svc.capture(data, len, &meta) == RpcStatus::CamCapture);
    CHECK(svc.stats().capture_errors == 1u && svc.stats().captures == 3u);
    CHECK(svc.capture_to_sd("/DCIM/fail.jpg", nullptr) ==
          RpcStatus::CamCapture);
    CHECK(svc.stats().capture_errors == 2u && svc.stats().sd_writes == 2u);

    /* Driver succeeds with zero-length buffer -> service error. */
    cam.fail_capture = false;
    cam.jpeg_len = 0u;
    CHECK(svc.capture(data, len, &meta) == RpcStatus::CamCapture);
    CHECK(svc.stats().capture_errors == 3u);
    cam.set_image("JPEGDATA-0123456789");

    /* SD write failure increments sd_write_errors but capture succeeded. */
    storage.write_status = RpcStatus::Fs;
    CHECK(svc.capture_to_sd("/DCIM/x.jpg", &meta) == RpcStatus::Fs);
    CHECK(svc.stats().sd_write_errors == 1u);
    CHECK(svc.stats().captures == 4u && svc.stats().sd_writes == 2u);
    storage.write_status = RpcStatus::Ok;

    /* Unmounted card -> NoCard without capturing. */
    storage.mounted = false;
    CHECK(svc.capture_to_sd("/DCIM/y.jpg", &meta) == RpcStatus::NoCard);
    CHECK(svc.stats().captures == 4u && storage.write_calls == 2);

    /* Bus reset success / failure. */
    CHECK(svc.bus_reset() == RpcStatus::Ok);
    CHECK(svc.stats().bus_resets == 1u && cam.reset_calls == 1);
    cam.fail_reset = true;
    CHECK(svc.bus_reset() == RpcStatus::I2cTimeout);
    CHECK(svc.stats().bus_resets == 1u && cam.reset_calls == 2);
    cam.fail_reset = false;

    /* Uninitialised service guards. */
    bk::services::CameraService uninit;
    CHECK(uninit.capture(data, len) == RpcStatus::BadArg);
    CHECK(uninit.bus_reset() == RpcStatus::BadArg);
    std::printf("[OK] CameraService capture / SD / stats / bus reset\n");
}

static void test_gc0312_and_board_config() {
    CHECK(bk::config::kPinLedBlue == 22u);
    CHECK(bk::config::kPinIrLed == 7u);
    CHECK(bk::config::kPinKeyMain == 2u);
    CHECK(bk::config::kPinKeySafeMode == 12u);
    CHECK(bk::config::kPinChargeStatus == 4u);
    CHECK(bk::config::kPinSdDetect == 23u);
    CHECK(bk::config::kGc0312I2cAddr7 == 0x21u);
    CHECK(bk::config::kGc0312ChipId == 0xB310u);
    CHECK(bk::config::kDefaultBatteryLowMv == 3400u);
    CHECK(bk::config::kMmioSctrlBase == 0x00800000u);
    CHECK(bk::config::kMmioIcuBase == 0x00802000u);
    CHECK(bk::config::kMmioI2c1Base == 0x00802300u);
    CHECK(bk::config::kMmioGpioBase == 0x00802800u);
    CHECK(bk::config::kMmioSaradcBase == 0x00802C00u);
    CHECK(bk::config::kMmioSdioBase == 0x00802D00u);
    CHECK(bk::config::kMmioEjpegBase == 0x00A03000u);
    CHECK(bk::config::kMmioYuvBufBase == 0x00A04000u);
    CHECK(bk::config::kGc0312InitCount == 287u);
    CHECK(bk::config::kGc0312InitTable[0].reg == 0xFEu &&
          bk::config::kGc0312InitTable[0].val == 0xF0u);
    CHECK(bk::config::kGc0312InitTable[286].reg == 0xF3u &&
          bk::config::kGc0312InitTable[286].val == 0xFFu);
    CHECK(std::strcmp(bk::config::kFirmwareVersion, BK_FW_VERSION) == 0);
    CHECK(bk::config::kStackRpcTcp == 6144u);
    CHECK(bk::config::kStackRpcUart == 3072u);
    CHECK(bk::config::kStackRpcUdp == 2560u);
    CHECK(bk::config::kStackSupervisor == 3072u);
    CHECK(bk::config::kStackMonitor == 2048u);
    CHECK(bk::config::kDefaultTcpPort == 4242u);
    CHECK(bk::config::kDefaultUdpPort == 4243u);
    CHECK(bk::config::kLogRingSize == 8192u);
    CHECK(bk::config::kMaxChunkData == 1008u);
    CHECK(bk::config::kMaxFrameSize == 1060u);
    CHECK(std::strcmp(bk::config::kOtaUpdatePath, "/ota/update.rbl") == 0);

    /* Plain RingBuffer<8> overwrite semantics sanity check. */
    bk::utils::RingBuffer<8> ring;
    CHECK(ring.capacity() == 8u && ring.used() == 0u && ring.dropped() == 0u);
    const uint8_t a[4] = {1, 2, 3, 4};
    const uint8_t b[6] = {5, 6, 7, 8, 9, 10};
    ring.write(a, sizeof(a));
    CHECK(ring.used() == 4u && ring.dropped() == 0u);
    ring.write(b, sizeof(b));
    CHECK(ring.used() == 8u && ring.dropped() == 2u);
    uint8_t out[8];
    size_t total = 0;
    CHECK(ring.read_at(0u, out, sizeof(out), &total) == 8u && total == 8u);
    const uint8_t expect[8] = {3, 4, 5, 6, 7, 8, 9, 10};
    CHECK(std::memcmp(out, expect, 8u) == 0);
    ring.write(b, sizeof(b)); /* still full, overwrites oldest 6 */
    CHECK(ring.used() == 8u && ring.dropped() == 8u);
    CHECK(ring.read_at(6u, out, 4u, &total) == 2u && out[0] == 9u &&
          out[1] == 10u);
    std::printf("[OK] config constants / GC0312 table / RingBuffer\n");
}

/* -------------------------------------------------- protocol test helpers */

struct TestLink {
    static constexpr size_t kMaxFrames = 40u;
    static constexpr size_t kFrameSize = bk::core::kRpcMaxFrameBytes;
    uint8_t frames[kMaxFrames][kFrameSize];
    size_t lens[kMaxFrames];
    size_t count;
};
static TestLink g_link;
static uint8_t g_rx_frame[bk::core::kRpcMaxFrameBytes];
static uint8_t g_reasm[4096];
static uint8_t g_sd_payload[2048];
static uint8_t g_cam_jpeg[1800];

static bool link_send(void* ctx, const uint8_t* frame, size_t len) {
    TestLink* link = static_cast<TestLink*>(ctx);
    if (link == nullptr || frame == nullptr ||
        link->count >= TestLink::kMaxFrames || len > TestLink::kFrameSize) {
        return false;
    }
    std::memcpy(link->frames[link->count], frame, len);
    link->lens[link->count] = len;
    ++link->count;
    return true;
}

static void dispatch_req(bk::protocol::RpcDispatcher& disp,
                         bk::protocol::RpcSession& sess, RpcCmd cmd,
                         uint32_t seq, const uint8_t* payload = nullptr,
                         uint16_t plen = 0u, bool dangerous = false,
                         bool auth = false, const uint8_t* key = nullptr,
                         size_t key_len = 0u, uint32_t nonce = 0u,
                         uint8_t ftype = bk::core::kRpcTypeReq) {
    static uint8_t s_req[bk::core::kRpcMaxFrameBytes];
    g_link.count = 0u;
    uint8_t flags = static_cast<uint8_t>(ftype & 0x03u);
    if (dangerous) flags |= bk::core::kRpcFlagDangerousAck;
    if (auth) flags |= bk::core::kRpcFlagAuth;
    size_t flen = 0u;
    CHECK(bk::core::encode_frame(
              flags, bk::core::to_u16(cmd), 0u, seq, payload, plen,
              auth ? key : nullptr, auth ? key_len : 0u, nonce, s_req,
              sizeof(s_req), &flen) == RpcStatus::Ok);
    bk::core::FrameView view{};
    CHECK(bk::core::decode_frame(
              s_req, flen, auth ? key : nullptr, auth ? key_len : 0u, nonce,
              &view, false) == RpcStatus::Ok);
    disp.dispatch_frame(sess, s_req, view);
}

static const uint8_t* find_resp(const TestLink& link, RpcCmd cmd, uint32_t seq,
                                RpcStatus& status, uint16_t& plen) {
    status = RpcStatus::BadArg;
    plen = 0u;
    for (size_t i = 0; i < link.count; ++i) {
        bk::core::FrameView v{};
        if (bk::core::decode_frame(link.frames[i], link.lens[i], nullptr, 0u,
                                   0u, &v) != RpcStatus::Ok) {
            continue;
        }
        if (v.type == bk::core::kRpcTypeResp &&
            v.cmd == bk::core::to_u16(cmd) && v.seq == seq) {
            status = static_cast<RpcStatus>(v.status);
            plen = v.payload_len;
            return v.payload;
        }
    }
    return nullptr;
}

static const uint8_t* find_event_payload(const TestLink& link, RpcCmd evt,
                                         uint16_t& plen, uint16_t& status) {
    plen = 0u;
    status = 0u;
    for (size_t i = 0; i < link.count; ++i) {
        bk::core::FrameView v{};
        if (bk::core::decode_frame(link.frames[i], link.lens[i], nullptr, 0u,
                                   0u, &v) != RpcStatus::Ok) {
            continue;
        }
        if (v.type == bk::core::kRpcTypeEvent &&
            v.cmd == bk::core::to_u16(evt)) {
            plen = v.payload_len;
            status = v.status;
            return v.payload;
        }
    }
    return nullptr;
}

struct TransferResult {
    bool found_event;
    bool saw_sof;
    bool saw_eof;
    uint32_t stream_id;
    uint32_t total_len;
    uint32_t evt_stream;
    uint32_t evt_sent;
    uint32_t evt_crc;
    uint16_t evt_status;
    size_t len;
    size_t chunk_count;
};

static TransferResult collect_transfer(const TestLink& link, RpcCmd cmd,
                                       uint32_t seq) {
    TransferResult r{};
    for (size_t i = 0; i < link.count; ++i) {
        bk::core::FrameView v{};
        if (bk::core::decode_frame(link.frames[i], link.lens[i], nullptr, 0u,
                                   0u, &v) != RpcStatus::Ok) {
            continue;
        }
        if (v.type == bk::core::kRpcTypeChunk &&
            v.cmd == bk::core::to_u16(cmd) && v.seq == seq) {
            bk::core::ChunkView cv{};
            if (bk::core::decode_chunk_payload(v.payload, v.payload_len, &cv) !=
                RpcStatus::Ok) {
                continue;
            }
            if (r.chunk_count == 0u) {
                r.stream_id = cv.stream_id;
                r.total_len = cv.total_len;
            }
            if ((cv.chunk_flags & bk::core::kRpcChunkFlagSof) != 0u)
                r.saw_sof = true;
            if ((cv.chunk_flags & bk::core::kRpcChunkFlagEof) != 0u)
                r.saw_eof = true;
            const size_t end = static_cast<size_t>(cv.offset) + cv.chunk_len;
            if (end <= sizeof(g_reasm)) {
                std::memcpy(g_reasm + cv.offset, cv.data, cv.chunk_len);
                if (end > r.len) r.len = end;
            }
            ++r.chunk_count;
        } else if (v.type == bk::core::kRpcTypeEvent &&
                   v.cmd == bk::core::to_u16(RpcCmd::EvtTransferDone) &&
                   v.payload_len >= 16u) {
            r.found_event = true;
            r.evt_stream = bk::utils::rd32_le(v.payload + 0);
            r.evt_sent = bk::utils::rd32_le(v.payload + 4);
            r.evt_crc = bk::utils::rd32_le(v.payload + 8);
            r.evt_status = bk::utils::rd16_le(v.payload + 12);
        }
    }
    return r;
}

static void test_rpc_stream_rx() {
    uint8_t f1[64];
    uint8_t f2[64];
    size_t l1 = 0u;
    size_t l2 = 0u;
    CHECK(bk::core::encode_frame(bk::core::kRpcTypeReq,
                                 bk::core::to_u16(RpcCmd::Ping), 0u, 7u,
                                 nullptr, 0u, nullptr, 0u, 0u, f1, sizeof(f1),
                                 &l1) == RpcStatus::Ok);
    CHECK(bk::core::encode_frame(bk::core::kRpcTypeReq,
                                 bk::core::to_u16(RpcCmd::SysInfo), 0u, 8u,
                                 nullptr, 0u, nullptr, 0u, 0u, f2, sizeof(f2),
                                 &l2) == RpcStatus::Ok);

    /* Garbage + bad magic + f1 + stray 0x42 + f2 (legacy resync pattern). */
    uint8_t combo[256];
    size_t pos = 0u;
    std::memcpy(combo, "JUNK", 4u);
    pos = 4u;
    combo[pos++] = 0x42u;
    combo[pos++] = 0x00u;
    std::memcpy(combo + pos, f1, l1);
    pos += l1;
    combo[pos++] = 0x42u;
    std::memcpy(combo + pos, f2, l2);
    pos += l2;

    bk::protocol::RpcStreamRx rx;
    bk::core::FrameView view{};
    size_t got = 0u;
    for (size_t i = 0; i < pos; ++i) {
        size_t used = 99u;
        const bool ok = rx.feed(combo + i, 1u, view, g_rx_frame,
                                sizeof(g_rx_frame), &used);
        CHECK(used == 1u);
        if (ok) {
            ++got;
            if (got == 1u) {
                CHECK(view.cmd == bk::core::to_u16(RpcCmd::Ping) &&
                      view.seq == 7u);
            } else if (got == 2u) {
                CHECK(view.cmd == bk::core::to_u16(RpcCmd::SysInfo) &&
                      view.seq == 8u);
            }
        }
    }
    CHECK(got == 2u);
    CHECK(rx.buffered() == 0u);

    /* Corrupted CRC frame is dropped and resynced to following frame. */
    uint8_t bad[64];
    std::memcpy(bad, f1, l1);
    bad[l1 - 1u] ^= 0xFFu;
    uint8_t combo2[160];
    size_t p2 = 0u;
    std::memcpy(combo2 + p2, bad, l1);
    p2 += l1;
    std::memcpy(combo2 + p2, f2, l2);
    p2 += l2;
    rx.reset();
    got = 0u;
    for (size_t i = 0; i < p2; ++i) {
        if (rx.feed(combo2 + i, 1u, view, g_rx_frame, sizeof(g_rx_frame))) {
            ++got;
            CHECK(view.cmd == bk::core::to_u16(RpcCmd::SysInfo) &&
                  view.seq == 8u);
        }
    }
    CHECK(got == 1u);

    /* Multiple frames in one feed; second stays buffered and drains with
     * nullptr/0 (consumed == input bytes copied). */
    uint8_t concat[128];
    std::memcpy(concat, f1, l1);
    std::memcpy(concat + l1, f2, l2);
    const size_t total = l1 + l2;
    rx.reset();
    size_t used = 0u;
    CHECK(rx.feed(concat, total, view, g_rx_frame, sizeof(g_rx_frame),
                  &used));
    CHECK(used == total);
    CHECK(view.cmd == bk::core::to_u16(RpcCmd::Ping) && view.seq == 7u);
    size_t used2 = 99u;
    CHECK(rx.feed(nullptr, 0u, view, g_rx_frame, sizeof(g_rx_frame),
                  &used2));
    CHECK(used2 == 0u);
    CHECK(view.cmd == bk::core::to_u16(RpcCmd::SysInfo) && view.seq == 8u);
    CHECK(!rx.feed(nullptr, 0u, view, g_rx_frame, sizeof(g_rx_frame)));

    /* Structurally valid frame with AUTH flag / tampered tag is accepted by
     * the framer (HMAC verification belongs to the dispatcher). */
    const uint8_t key[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                             '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    uint8_t aframe[64];
    size_t alen = 0u;
    CHECK(bk::core::encode_frame(
              bk::core::kRpcTypeReq | bk::core::kRpcFlagAuth,
              bk::core::to_u16(RpcCmd::Ping), 0u, 9u, nullptr, 0u, key,
              sizeof(key), 0x11223344u, aframe, sizeof(aframe), &alen) ==
          RpcStatus::Ok);
    aframe[16] ^= 0xFFu; /* tamper auth tag, then fix CRC */
    bk::utils::wr32_le(aframe + alen - 4u,
                       bk::utils::crc32(aframe, alen - 4u));
    rx.reset();
    CHECK(rx.feed(aframe, alen, view, g_rx_frame, sizeof(g_rx_frame)));
    CHECK((view.flags & bk::core::kRpcFlagAuth) != 0u);
    CHECK(view.auth_tag != nullptr && view.payload_len == 0u);

    /* Caller output buffer must be large enough; legacy argument order. */
    rx.reset();
    used = 99u;
    CHECK(!rx.feed(f1, l1, &used, view, g_rx_frame, 32u));
    CHECK(used == 0u);
    CHECK(rx.feed(f1, l1, &used, view, g_rx_frame, sizeof(g_rx_frame)));
    CHECK(view.cmd == bk::core::to_u16(RpcCmd::Ping) && used == l1);
    std::printf("[OK] RpcStreamRx resync / multi-frame / consumed\n");
}

/* ------------------------------------------------ dispatcher test hooks */

static bk::services::BootGuardService* g_proto_bg = nullptr;
static RpcStatus proto_ota_pending_cb(void* ctx, const char* version) {
    (void)ctx;
    return g_proto_bg != nullptr ? g_proto_bg->set_ota_pending(version)
                                 : RpcStatus::Ok;
}
static uint8_t g_proto_mem[0x4000];
static bk::core::CrashRecord g_proto_crash{};
static bool g_proto_crash_valid = false;
static int g_proto_reboot_calls = 0;
static int g_proto_factory_calls = 0;

static void proto_sys_info_hook(void* ctx, bk::protocol::SysInfoExtra& out) {
    (void)ctx;
    out.wifi_mode = 1u;
    out.connected = 1u;
    out.rssi = static_cast<int8_t>(-55);
    copy_fixed(out.ip, sizeof(out.ip), "192.168.10.143");
    const uint8_t mac[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    std::memcpy(out.mac, mac, sizeof(mac));
    out.free_heap = 123456u;
}

static bool proto_crash_get(void* ctx, bk::core::CrashRecord& out) {
    (void)ctx;
    if (!g_proto_crash_valid) return false;
    out = g_proto_crash;
    return true;
}
static bool proto_crash_clear(void* ctx) {
    (void)ctx;
    g_proto_crash_valid = false;
    return true;
}
static bool proto_mem_bounds(uint32_t addr, uint32_t len) {
    return addr >= 0x00800000u &&
           static_cast<uint64_t>(addr) + len <=
               static_cast<uint64_t>(0x00800000u) +
                   static_cast<uint64_t>(sizeof(g_proto_mem));
}
static bool proto_mem_peek(void* ctx, uint32_t addr, uint32_t& value) {
    (void)ctx;
    if (!proto_mem_bounds(addr, 4u)) return false;
    value = bk::utils::rd32_le(g_proto_mem + (addr - 0x00800000u));
    return true;
}
static bool proto_mem_poke(void* ctx, uint32_t addr, uint32_t value) {
    (void)ctx;
    if (!proto_mem_bounds(addr, 4u)) return false;
    bk::utils::wr32_le(g_proto_mem + (addr - 0x00800000u), value);
    return true;
}
static bool proto_mem_dump(void* ctx, uint32_t addr, uint8_t* out,
                           uint32_t len) {
    (void)ctx;
    if (out == nullptr || !proto_mem_bounds(addr, len)) return false;
    std::memcpy(out, g_proto_mem + (addr - 0x00800000u), len);
    return true;
}
static void proto_reboot_hook(void* ctx) {
    (void)ctx;
    ++g_proto_reboot_calls;
}
static bool proto_factory_hook(void* ctx) {
    (void)ctx;
    ++g_proto_factory_calls;
    return true;
}

static void test_rpc_dispatcher() {
    const uint8_t key[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                             '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    flash_erase_all();
    FakeFlash flash(g_flash, sizeof(g_flash));
    bk::services::ConfigService cfg;
    cfg.init(&flash);
    CHECK(cfg.load() == RpcStatus::Ok);
    bk::services::BootGuardService bg;
    bg.init(&flash);
    CHECK(bg.early_init(false, 0x12345678u, false) == RpcStatus::Ok);
    bk::services::LogService log;
    log.init(bk::core::LogLevel::Info, false);
    const char* hello_msg = "hello log";
    log.log_raw(bk::core::LogLevel::Info,
                reinterpret_cast<const uint8_t*>(hello_msg), 9u);
    FakeTime time(5000u, 1u);
    bk::services::AuthService auth;
    auth.init(key, sizeof(key), &time);
    g_proto_bg = &bg;
    bk::services::OtaService ota;
    ota.init(&flash, proto_ota_pending_cb, nullptr);
    FakeGpio gpio;
    FakeAdc adc;
    FakeI2c i2c;
    FakeStorage storage;
    FakeCamera cam;
    for (size_t i = 0; i < sizeof(g_cam_jpeg); ++i) {
        g_cam_jpeg[i] = static_cast<uint8_t>((i * 17u + 3u) & 0xFFu);
    }
    cam.set_image_data(g_cam_jpeg,
                       static_cast<uint32_t>(sizeof(g_cam_jpeg)));
    bk::services::CameraService camera;
    camera.init(&cam, &storage, &time);
    for (size_t i = 0; i < sizeof(g_proto_mem); ++i) {
        g_proto_mem[i] = static_cast<uint8_t>((i * 7u + 1u) & 0xFFu);
    }
    g_proto_crash_valid = false;
    g_proto_reboot_calls = 0;
    g_proto_factory_calls = 0;
    storage.entry_count = 2u;
    copy_fixed(storage.entries[0].name, sizeof(storage.entries[0].name),
               "DCIM");
    storage.entries[0].size = 0u;
    storage.entries[0].is_dir = 1u;
    copy_fixed(storage.entries[1].name, sizeof(storage.entries[1].name),
               "test.bin");
    storage.entries[1].size = 1300u;
    storage.entries[1].is_dir = 0u;

    bk::protocol::DispatcherDeps deps{};
    deps.config = &cfg;
    deps.boot_guard = &bg;
    deps.log = &log;
    deps.ota = &ota;
    deps.auth = &auth;
    deps.camera = &camera;
    deps.gpio = &gpio;
    deps.adc = &adc;
    deps.i2c = &i2c;
    deps.storage = &storage;
    deps.time = &time;
    deps.system.ctx = nullptr;
    deps.system.sys_info = proto_sys_info_hook;
    deps.system.stats = nullptr;
    deps.system.crash_get = proto_crash_get;
    deps.system.crash_clear = proto_crash_clear;
    deps.system.mem_peek = proto_mem_peek;
    deps.system.mem_poke = proto_mem_poke;
    deps.system.mem_dump = proto_mem_dump;
    deps.system.reboot = proto_reboot_hook;
    deps.system.factory_reset = proto_factory_hook;

    bk::protocol::RpcDispatcher disp;
    disp.init(deps);
    bk::protocol::RpcSession sess{};
    g_link.count = 0u;
    disp.init_session(sess, "tcp", true, link_send, &g_link);
    CHECK(sess.transport_name != nullptr &&
          std::strcmp(sess.transport_name, "tcp") == 0);
    CHECK(sess.is_network && !sess.authed && sess.send == link_send);
    CHECK(sess.session_nonce != 0u);

    uint32_t seq = 1u;

    /* ---------------- 0x00xx system / log / crash / diag ---------------- */
    {
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::Ping, s);
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint8_t* pl = find_resp(g_link, RpcCmd::Ping, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 4u);
    }
    {
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::SysInfo, s);
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint8_t* pl = find_resp(g_link, RpcCmd::SysInfo, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 76u);
        if (pl != nullptr && plen == 76u) {
            CHECK(std::strcmp(reinterpret_cast<const char*>(pl),
                              BK_FW_VERSION) == 0);
            CHECK(bk::utils::rd32_le(pl + 24) != 0u);
            CHECK(bk::utils::rd32_le(pl + 28) == 0x12345678u);
            CHECK(bk::utils::rd16_le(pl + 32) == 1u);
            CHECK(pl[34] == 0u && pl[35] == 0u);
            CHECK(pl[36] == 1u && pl[37] == 1u);
            CHECK(pl[38] == static_cast<uint8_t>(-55));
            CHECK(pl[39] == 0u);
            CHECK(std::strcmp(reinterpret_cast<const char*>(pl + 40),
                              "192.168.10.143") == 0);
            CHECK(pl[56] == 0xAAu && pl[61] == 0xFFu);
            CHECK(bk::utils::rd16_le(pl + 62) == 4242u);
            CHECK(bk::utils::rd32_le(pl + 64) == 0u);
            CHECK(bk::utils::rd32_le(pl + 68) == 123456u);
            CHECK(bk::utils::rd32_le(pl + 72) ==
                  bk::config::kOtaDlSize);
        }
    }
    {
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::Stats, s);
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint8_t* pl = find_resp(g_link, RpcCmd::Stats, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 24u);
        if (pl != nullptr && plen == 24u) {
            CHECK(bk::utils::rd32_le(pl + 0) != 0u);
            CHECK(bk::utils::rd32_le(pl + 4) == 0x12345678u);
            CHECK(bk::utils::rd32_le(pl + 8) == 123456u);
            CHECK(bk::utils::rd32_le(pl + 12) == 9u);
            CHECK(bk::utils::rd32_le(pl + 16) == 0u);
            CHECK(bk::utils::rd16_le(pl + 20) == 1u);
            CHECK(bk::utils::rd16_le(pl + 22) == 0u);
        }
    }
    {
        uint8_t lvl = 2u;
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::LogSetLevel, s, &lvl, 1u);
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        CHECK(find_resp(g_link, RpcCmd::LogSetLevel, s, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && log.level() == bk::core::LogLevel::Warn);
        lvl = 9u;
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::LogSetLevel, s2, &lvl, 1u);
        CHECK(find_resp(g_link, RpcCmd::LogSetLevel, s2, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::BadArg);
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::LogSetLevel, s3, nullptr, 0u);
        CHECK(find_resp(g_link, RpcCmd::LogSetLevel, s3, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::BadLen);
        lvl = 3u;
        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::LogSetLevel, s4, &lvl, 1u);
        CHECK(find_resp(g_link, RpcCmd::LogSetLevel, s4, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::Ok && log.level() == bk::core::LogLevel::Info);
    }
    {
        uint8_t req[8];
        bk::utils::wr32_le(req + 0, 0u);
        bk::utils::wr32_le(req + 4, 64u);
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::LogPull, s, req, 8u);
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint8_t* pl = find_resp(g_link, RpcCmd::LogPull, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 12u);
        if (pl != nullptr && plen == 12u) {
            const uint32_t sid = bk::utils::rd32_le(pl + 0);
            CHECK(bk::utils::rd32_le(pl + 4) == 9u);
            CHECK(bk::utils::rd32_le(pl + 8) == 0u);
            TransferResult tr = collect_transfer(g_link, RpcCmd::LogPull, s);
            CHECK(tr.len == 9u && tr.chunk_count == 1u && tr.saw_sof &&
                  tr.saw_eof);
            CHECK(std::memcmp(g_reasm, "hello log", 9u) == 0);
            CHECK(tr.found_event && tr.evt_stream == sid &&
                  tr.evt_sent == 9u && tr.evt_status == 0u);
            CHECK(tr.evt_crc == bk::utils::crc32(g_reasm, 9u));
        }
        /* Offset slice */
        bk::utils::wr32_le(req + 0, 6u);
        bk::utils::wr32_le(req + 4, 64u);
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::LogPull, s2, req, 8u);
        pl = find_resp(g_link, RpcCmd::LogPull, s2, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 12u);
        if (pl != nullptr && plen == 12u) {
            CHECK(bk::utils::rd32_le(pl + 4) == 3u);
            CHECK(bk::utils::rd32_le(pl + 8) == 6u);
            TransferResult tr = collect_transfer(g_link, RpcCmd::LogPull, s2);
            CHECK(tr.len == 3u && std::memcmp(g_reasm, "log", 3u) == 0);
            CHECK(tr.found_event && tr.evt_sent == 3u &&
                  tr.evt_crc == bk::utils::crc32(g_reasm, 3u));
        }
        /* Multi-chunk log pull (1500 B extra -> 1509 B total). */
        static uint8_t logblob[1500];
        for (size_t i = 0; i < sizeof(logblob); ++i) {
            logblob[i] = static_cast<uint8_t>((i * 5u + 2u) & 0xFFu);
        }
        log.log_raw(bk::core::LogLevel::Info, logblob, sizeof(logblob));
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::LogPull, s3, nullptr, 0u);
        pl = find_resp(g_link, RpcCmd::LogPull, s3, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok &&
              bk::utils::rd32_le(pl + 4) == 1509u);
        TransferResult tr = collect_transfer(g_link, RpcCmd::LogPull, s3);
        CHECK(tr.len == 1509u && tr.chunk_count == 2u && tr.saw_sof &&
              tr.saw_eof);
        CHECK(std::memcmp(g_reasm, "hello log", 9u) == 0);
        CHECK(std::memcmp(g_reasm + 9, logblob, sizeof(logblob)) == 0);
        CHECK(tr.found_event && tr.evt_sent == 1509u &&
              tr.evt_crc == bk::utils::crc32(g_reasm, 1509u));
    }
    {
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::CrashGet, s);
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint8_t* pl = find_resp(g_link, RpcCmd::CrashGet, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 0u);

        std::memset(&g_proto_crash, 0, sizeof(g_proto_crash));
        g_proto_crash.magic = bk::core::kCrashMagic;
        g_proto_crash.ver = bk::core::kCrashVersion;
        g_proto_crash.exc_type = bk::core::kExcDabt;
        g_proto_crash.uptime_ms = 4321u;
        g_proto_crash.last_cmd = bk::core::to_u16(RpcCmd::Ping);
        g_proto_crash.pc = 0x00012345u;
        g_proto_crash.lr = 0x00011111u;
        g_proto_crash.sp = 0x00022222u;
        g_proto_crash.spsr = 0x00033333u;
        g_proto_crash_valid = true;
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::CrashGet, s2);
        pl = find_resp(g_link, RpcCmd::CrashGet, s2, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 88u);
        if (pl != nullptr && plen == 88u) {
            CHECK(std::memcmp(pl, &g_proto_crash, 88u) == 0);
        }
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::CrashClear, s3);
        CHECK(find_resp(g_link, RpcCmd::CrashClear, s3, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && !g_proto_crash_valid);
        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::CrashGet, s4);
        pl = find_resp(g_link, RpcCmd::CrashGet, s4, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 0u);
    }
    {
        uint8_t req[8];
        const uint32_t peek_addr = 0x00800100u;
        bk::utils::wr32_le(g_proto_mem + 0x100, 0x11223344u);
        bk::utils::wr32_le(req, peek_addr);
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::MemPeek, s, req, 4u);
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint8_t* pl = find_resp(g_link, RpcCmd::MemPeek, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 8u);
        if (pl != nullptr && plen == 8u) {
            CHECK(bk::utils::rd32_le(pl + 0) == peek_addr);
            CHECK(bk::utils::rd32_le(pl + 4) == 0x11223344u);
        }
        bk::utils::wr32_le(req, 0x00000000u);
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::MemPeek, s2, req, 4u);
        CHECK(find_resp(g_link, RpcCmd::MemPeek, s2, st, plen) != nullptr);
        CHECK(st == RpcStatus::AddrNotAllowed);
        bk::utils::wr32_le(req, 0x00800102u);
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::MemPeek, s3, req, 4u);
        CHECK(find_resp(g_link, RpcCmd::MemPeek, s3, st, plen) != nullptr);
        CHECK(st == RpcStatus::AddrNotAllowed);

        /* MemPoke requires FLAG_DANGEROUS_ACK. */
        bk::utils::wr32_le(req + 0, peek_addr);
        bk::utils::wr32_le(req + 4, 0x55667788u);
        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::MemPoke, s4, req, 8u);
        CHECK(find_resp(g_link, RpcCmd::MemPoke, s4, st, plen) != nullptr);
        CHECK(st == RpcStatus::ForbiddenDangerous);
        CHECK(bk::utils::rd32_le(g_proto_mem + 0x100) == 0x11223344u);
        const uint32_t s5 = seq++;
        dispatch_req(disp, sess, RpcCmd::MemPoke, s5, req, 8u, true);
        CHECK(find_resp(g_link, RpcCmd::MemPoke, s5, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok);
        CHECK(bk::utils::rd32_le(g_proto_mem + 0x100) == 0x55667788u);

        /* MemDump chunked transfer + validation. */
        bk::utils::wr32_le(req + 0, 0x00800000u);
        bk::utils::wr32_le(req + 4, 48u);
        const uint32_t s6 = seq++;
        dispatch_req(disp, sess, RpcCmd::MemDump, s6, req, 8u);
        pl = find_resp(g_link, RpcCmd::MemDump, s6, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 12u);
        if (pl != nullptr && plen == 12u) {
            CHECK(bk::utils::rd32_le(pl + 4) == 48u);
            CHECK(bk::utils::rd32_le(pl + 8) == 0x00800000u);
            TransferResult tr = collect_transfer(g_link, RpcCmd::MemDump, s6);
            CHECK(tr.len == 48u && tr.saw_sof && tr.saw_eof &&
                  tr.chunk_count == 1u);
            CHECK(std::memcmp(g_reasm, g_proto_mem, 48u) == 0);
            CHECK(tr.found_event && tr.evt_sent == 48u &&
                  tr.evt_status == 0u &&
                  tr.evt_crc == bk::utils::crc32(g_reasm, 48u));
        }
        bk::utils::wr32_le(req + 0, 0x00800000u);
        bk::utils::wr32_le(req + 4, 513u);
        const uint32_t s7 = seq++;
        dispatch_req(disp, sess, RpcCmd::MemDump, s7, req, 8u);
        CHECK(find_resp(g_link, RpcCmd::MemDump, s7, st, plen) != nullptr);
        CHECK(st == RpcStatus::BadLen);
        bk::utils::wr32_le(req + 0, 0x00803FF0u);
        bk::utils::wr32_le(req + 4, 32u);
        const uint32_t s8 = seq++;
        dispatch_req(disp, sess, RpcCmd::MemDump, s8, req, 8u);
        CHECK(find_resp(g_link, RpcCmd::MemDump, s8, st, plen) != nullptr);
        CHECK(st == RpcStatus::AddrNotAllowed);
    }
    {
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::SelfTestRun, s);
        CHECK(find_resp(g_link, RpcCmd::SelfTestRun, s, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && plen == 4u);

        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::Reboot, s2);
        CHECK(find_resp(g_link, RpcCmd::Reboot, s2, st, plen) != nullptr);
        CHECK(st == RpcStatus::ForbiddenDangerous);
        CHECK(!disp.pending_reboot() && g_proto_reboot_calls == 0);
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::Reboot, s3, nullptr, 0u, true);
        CHECK(find_resp(g_link, RpcCmd::Reboot, s3, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && disp.pending_reboot());
        CHECK(g_proto_reboot_calls == 1);
        CHECK(disp.take_pending_reboot());
        CHECK(!disp.take_pending_reboot());

        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::FactoryReset, s4);
        CHECK(find_resp(g_link, RpcCmd::FactoryReset, s4, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::ForbiddenDangerous);
        const uint32_t s5 = seq++;
        dispatch_req(disp, sess, RpcCmd::FactoryReset, s5, nullptr, 0u, true);
        CHECK(find_resp(g_link, RpcCmd::FactoryReset, s5, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::Ok && g_proto_factory_calls == 1);
        CHECK(disp.take_pending_reboot());

        const uint32_t s6 = seq++;
        dispatch_req(disp, sess, static_cast<RpcCmd>(0x00EEu), s6);
        CHECK(find_resp(g_link, static_cast<RpcCmd>(0x00EEu), s6, st,
                        plen) != nullptr);
        CHECK(st == RpcStatus::Unsupported);
    }

    /* ---------------- 0x01xx auth / config ---------------- */
    {
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        uint8_t key_byte = static_cast<uint8_t>(ConfigKey::LogLevel);
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgGet, s, &key_byte, 1u);
        const uint8_t* pl = find_resp(g_link, RpcCmd::CfgGet, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 2u);
        if (pl != nullptr && plen == 2u) {
            CHECK(pl[0] == key_byte && pl[1] == 3u);
        }
        key_byte = static_cast<uint8_t>(ConfigKey::AuthKey);
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgGet, s2, &key_byte, 1u);
        CHECK(find_resp(g_link, RpcCmd::CfgGet, s2, st, plen) != nullptr);
        CHECK(st == RpcStatus::AuthFail && plen == 0u);
        key_byte = 0x7Fu;
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgGet, s3, &key_byte, 1u);
        CHECK(find_resp(g_link, RpcCmd::CfgGet, s3, st, plen) != nullptr);
        CHECK(st == RpcStatus::BadArg);

        /* CfgSet + dangerous gate + log level side effect. */
        uint8_t setbuf[32];
        setbuf[0] = static_cast<uint8_t>(ConfigKey::DeviceId);
        const char* dev = "cam-01";
        std::memcpy(setbuf + 1, dev, 6u);
        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgSet, s4, setbuf, 7u);
        CHECK(find_resp(g_link, RpcCmd::CfgSet, s4, st, plen) != nullptr);
        CHECK(st == RpcStatus::ForbiddenDangerous);
        const uint32_t s5 = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgSet, s5, setbuf, 7u, true);
        CHECK(find_resp(g_link, RpcCmd::CfgSet, s5, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok);
        CHECK(std::strcmp(cfg.config().device_id, "cam-01") == 0);
        setbuf[0] = static_cast<uint8_t>(ConfigKey::LogLevel);
        setbuf[1] = 2u;
        const uint32_t s6 = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgSet, s6, setbuf, 2u, true);
        CHECK(find_resp(g_link, RpcCmd::CfgSet, s6, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && cfg.config().log_level == 2u);
        CHECK(log.level() == bk::core::LogLevel::Warn);
        setbuf[1] = 3u;
        const uint32_t s7 = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgSet, s7, setbuf, 2u, true);
        CHECK(find_resp(g_link, RpcCmd::CfgSet, s7, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && log.level() == bk::core::LogLevel::Info);
        setbuf[0] = 0x7Fu;
        const uint32_t s8 = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgSet, s8, setbuf, 2u, true);
        CHECK(find_resp(g_link, RpcCmd::CfgSet, s8, st, plen) != nullptr);
        CHECK(st == RpcStatus::BadArg);

        /* Battery threshold set + save (dangerous gate). */
        setbuf[0] = static_cast<uint8_t>(ConfigKey::BatteryLowMv);
        bk::utils::wr16_le(setbuf + 1, 3500u);
        const uint32_t s9 = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgSet, s9, setbuf, 3u, true);
        CHECK(find_resp(g_link, RpcCmd::CfgSet, s9, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && cfg.config().battery_low_mv == 3500u);
        const uint32_t s10 = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgSave, s10);
        CHECK(find_resp(g_link, RpcCmd::CfgSave, s10, st, plen) != nullptr);
        CHECK(st == RpcStatus::ForbiddenDangerous);
        const uint32_t s11 = seq++;
        dispatch_req(disp, sess, RpcCmd::CfgSave, s11, nullptr, 0u, true);
        CHECK(find_resp(g_link, RpcCmd::CfgSave, s11, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && cfg.config().seq == 1u);
        CHECK(std::memcmp(g_flash + bk::config::kCfgSlotAAddr, "CFG2", 4u) ==
              0);
    }
    {
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::GetNonce, s);
        const uint8_t* pl = find_resp(g_link, RpcCmd::GetNonce, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 4u);
        if (pl != nullptr && plen == 4u) {
            const uint32_t nonce = bk::utils::rd32_le(pl);
            CHECK(nonce != 0u && sess.session_nonce == nonce);
        }
        CHECK(!sess.authed);

        uint8_t one = 1u;
        CHECK(cfg.set_param(ConfigKey::AuthKey, key, sizeof(key)) ==
              RpcStatus::Ok);
        CHECK(cfg.set_param(ConfigKey::AuthRequired, &one, 1u) ==
              RpcStatus::Ok);

        const uint8_t pin = bk::config::kPinKeyMain;
        gpio.levels[pin] = 1u;
        const uint32_t s1 = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioGet, s1, &pin, 1u);
        CHECK(find_resp(g_link, RpcCmd::GpioGet, s1, st, plen) != nullptr);
        CHECK(st == RpcStatus::AuthRequired);

        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::Ping, s2);
        CHECK(find_resp(g_link, RpcCmd::Ping, s2, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok); /* public command */

        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::AuthLogin, s3);
        CHECK(find_resp(g_link, RpcCmd::AuthLogin, s3, st, plen) != nullptr);
        CHECK(st == RpcStatus::AuthRequired);

        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::AuthLogin, s4, nullptr, 0u, false,
                     true, key, sizeof(key), sess.session_nonce ^ 0x1u);
        CHECK(find_resp(g_link, RpcCmd::AuthLogin, s4, st, plen) != nullptr);
        CHECK(st == RpcStatus::AuthFail && !sess.authed);

        const uint32_t n = sess.session_nonce;
        const uint32_t s5 = seq++;
        dispatch_req(disp, sess, RpcCmd::AuthLogin, s5, nullptr, 0u, false,
                     true, key, sizeof(key), n);
        CHECK(find_resp(g_link, RpcCmd::AuthLogin, s5, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && sess.authed);
        CHECK(sess.last_auth_seq == s5 && auth.is_authenticated());

        const uint32_t s6 = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioGet, s6, &pin, 1u, false, true,
                     key, sizeof(key), n);
        pl = find_resp(g_link, RpcCmd::GpioGet, s6, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 2u);
        if (pl != nullptr && plen == 2u) {
            CHECK(pl[0] == pin && pl[1] == 1u);
        }
        CHECK(sess.last_auth_seq == s6);

        /* Replay same seq rejected. */
        dispatch_req(disp, sess, RpcCmd::GpioGet, s6, &pin, 1u, false, true,
                     key, sizeof(key), n);
        CHECK(find_resp(g_link, RpcCmd::GpioGet, s6, st, plen) != nullptr);
        CHECK(st == RpcStatus::AuthFail);

        const uint32_t s7 = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioGet, s7, &pin, 1u, false, true,
                     key, sizeof(key), n);
        CHECK(find_resp(g_link, RpcCmd::GpioGet, s7, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && sess.last_auth_seq == s7);

        const uint32_t s8 = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioGet, s8, &pin, 1u, false, true,
                     key, sizeof(key), n ^ 0x55u);
        CHECK(find_resp(g_link, RpcCmd::GpioGet, s8, st, plen) != nullptr);
        CHECK(st == RpcStatus::AuthFail);

        /* Logged-in session may issue protected commands without per-frame
         * AUTH tag (gate is satisfied by session.authed). */
        const uint32_t s9 = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioGet, s9, &pin, 1u);
        pl = find_resp(g_link, RpcCmd::GpioGet, s9, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 2u);
        if (pl != nullptr && plen == 2u) {
            CHECK(pl[0] == pin && pl[1] == 1u);
        }

        uint8_t zero = 0u;
        CHECK(cfg.set_param(ConfigKey::AuthRequired, &zero, 1u) ==
              RpcStatus::Ok);
    }

    /* ---------------- 0x03xx GPIO / SARADC / I2C1 ---------------- */
    {
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint8_t pin = bk::config::kPinKeyMain;
        gpio.levels[pin] = 1u;
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioGet, s, &pin, 1u);
        const uint8_t* pl = find_resp(g_link, RpcCmd::GpioGet, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 2u);
        if (pl != nullptr && plen == 2u) {
            CHECK(pl[0] == pin && pl[1] == 1u);
        }
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioGet, s2, nullptr, 0u);
        CHECK(find_resp(g_link, RpcCmd::GpioGet, s2, st, plen) != nullptr);
        CHECK(st == RpcStatus::BadLen);
        uint8_t bad_pin = 40u;
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioGet, s3, &bad_pin, 1u);
        CHECK(find_resp(g_link, RpcCmd::GpioGet, s3, st, plen) != nullptr);
        CHECK(st == RpcStatus::BadArg);

        uint8_t gset[2] = {bk::config::kPinLedBlue, 1u};
        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioSet, s4, gset, 2u);
        CHECK(find_resp(g_link, RpcCmd::GpioSet, s4, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok &&
              gpio.levels[bk::config::kPinLedBlue] == 1u);
        gset[1] = 2u;
        const uint32_t s5 = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioSet, s5, gset, 2u);
        CHECK(find_resp(g_link, RpcCmd::GpioSet, s5, st, plen) != nullptr);
        CHECK(st == RpcStatus::BadArg);
        gset[0] = 40u;
        gset[1] = 1u;
        const uint32_t s6 = seq++;
        dispatch_req(disp, sess, RpcCmd::GpioSet, s6, gset, 2u);
        CHECK(find_resp(g_link, RpcCmd::GpioSet, s6, st, plen) != nullptr);
        CHECK(st == RpcStatus::BadArg);
    }
    {
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        adc.mv = 3650u;
        adc.valid = true;
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::AdcRead, s);
        const uint8_t* pl = find_resp(g_link, RpcCmd::AdcRead, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 8u);
        if (pl != nullptr && plen == 8u) {
            CHECK(bk::utils::rd16_le(pl + 0) == 3650u);
            CHECK(bk::utils::rd16_le(pl + 2) == 3650u);
            CHECK(pl[4] == bk::config::kAdcBatteryChannel && pl[5] == 1u);
            CHECK(bk::utils::rd16_le(pl + 6) == 0u);
        }
        uint8_t ch = 2u;
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::AdcRead, s2, &ch, 1u);
        pl = find_resp(g_link, RpcCmd::AdcRead, s2, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 8u &&
              pl[4] == 2u && adc.last_channel == 2u);
        ch = 16u;
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::AdcRead, s3, &ch, 1u);
        CHECK(find_resp(g_link, RpcCmd::AdcRead, s3, st, plen) != nullptr);
        CHECK(st == RpcStatus::BadArg);
        adc.valid = false;
        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::AdcRead, s4);
        CHECK(find_resp(g_link, RpcCmd::AdcRead, s4, st, plen) != nullptr);
        CHECK(st == RpcStatus::Timeout);
        adc.valid = true;
    }
    {
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        std::memset(i2c.present, 0, sizeof(i2c.present));
        i2c.present[0x21] = true;
        i2c.present[0x50] = true;
        i2c.reg_values[0x21] = 0x5Au;
        i2c.probe_calls = 0;
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::I2cScan, s);
        const uint8_t* pl = find_resp(g_link, RpcCmd::I2cScan, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 3u);
        if (pl != nullptr && plen == 3u) {
            CHECK(pl[0] == 2u && pl[1] == 0x21u && pl[2] == 0x50u);
        }
        CHECK(i2c.probe_calls == 112);
        uint8_t rreq[2] = {0x21u, 0xABu};
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::I2cRegRead, s2, rreq, 2u);
        pl = find_resp(g_link, RpcCmd::I2cRegRead, s2, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 3u);
        if (pl != nullptr && plen == 3u) {
            CHECK(pl[0] == 0x21u && pl[1] == 0xABu && pl[2] == 0x5Au);
        }
        rreq[0] = 0x22u;
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::I2cRegRead, s3, rreq, 2u);
        CHECK(find_resp(g_link, RpcCmd::I2cRegRead, s3, st, plen) != nullptr);
        CHECK(st == RpcStatus::I2cNack);
        uint8_t wreq[3] = {0x21u, 0xABu, 0x77u};
        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::I2cRegWrite, s4, wreq, 3u);
        CHECK(find_resp(g_link, RpcCmd::I2cRegWrite, s4, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && i2c.reg_values[0x21] == 0x77u);
        CHECK(i2c.last_addr == 0x21u && i2c.last_reg == 0xABu &&
              i2c.last_val == 0x77u);
        wreq[0] = 0x22u;
        const uint32_t s5 = seq++;
        dispatch_req(disp, sess, RpcCmd::I2cRegWrite, s5, wreq, 3u);
        CHECK(find_resp(g_link, RpcCmd::I2cRegWrite, s5, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::I2cNack);
        wreq[0] = 0x80u;
        const uint32_t s6 = seq++;
        dispatch_req(disp, sess, RpcCmd::I2cRegWrite, s6, wreq, 3u);
        CHECK(find_resp(g_link, RpcCmd::I2cRegWrite, s6, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::BadArg);
    }

    /* ---------------- 0x04xx camera ---------------- */
    {
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::CamInfo, s);
        const uint8_t* pl = find_resp(g_link, RpcCmd::CamInfo, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 16u);
        if (pl != nullptr && plen == 16u) {
            CHECK(bk::utils::rd16_le(pl + 0) == bk::config::kGc0312ChipId);
            CHECK(pl[2] == bk::config::kGc0312I2cAddr7 && pl[3] == 1u);
            CHECK(bk::utils::rd16_le(pl + 4) == 640u);
            CHECK(bk::utils::rd16_le(pl + 6) == 480u);
            CHECK(pl[8] == 1u);
            CHECK(bk::utils::rd32_le(pl + 12) == 65536u);
        }
        uint8_t preq[6];
        bk::utils::wr16_le(preq + 0, 800u);
        bk::utils::wr16_le(preq + 2, 600u);
        bk::utils::wr16_le(preq + 4, 75u);
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::CamSetParam, s2, preq, 6u);
        CHECK(find_resp(g_link, RpcCmd::CamSetParam, s2, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::Ok && cam.last_param.width == 800u &&
              cam.last_param.height == 600u &&
              cam.last_param.quality == 75u);
        CHECK(camera.stats().param_updates == 1u);
        bk::utils::wr16_le(preq + 0, 0u);
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::CamSetParam, s3, preq, 6u);
        CHECK(find_resp(g_link, RpcCmd::CamSetParam, s3, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::BadArg);
        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::CamSetParam, s4, preq, 5u);
        CHECK(find_resp(g_link, RpcCmd::CamSetParam, s4, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::BadLen);
        cam.width = 800u;
        cam.height = 600u;
        camera.init(&cam, &storage, &time);
        cam.set_image_data(g_cam_jpeg,
                           static_cast<uint32_t>(sizeof(g_cam_jpeg)));
        const uint32_t s5 = seq++;
        dispatch_req(disp, sess, RpcCmd::CamCapture, s5);
        pl = find_resp(g_link, RpcCmd::CamCapture, s5, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 28u);
        if (pl != nullptr && plen == 28u) {
            const uint32_t stream_id = bk::utils::rd32_le(pl + 0);
            const uint32_t size = bk::utils::rd32_le(pl + 4);
            CHECK(size == sizeof(g_cam_jpeg));
            CHECK(bk::utils::rd32_le(pl + 8) == 800u);
            CHECK(bk::utils::rd32_le(pl + 12) == 600u);
            CHECK(bk::utils::rd32_le(pl + 16) == 1u);
            const uint32_t crc = bk::utils::rd32_le(pl + 24);
            CHECK(crc == bk::utils::crc32(
                              g_cam_jpeg, sizeof(g_cam_jpeg)));
            TransferResult tr =
                collect_transfer(g_link, RpcCmd::CamCapture, s5);
            CHECK(tr.len == sizeof(g_cam_jpeg) && tr.chunk_count == 2u &&
                  tr.saw_sof && tr.saw_eof);
            CHECK(tr.stream_id == stream_id &&
                  tr.total_len == sizeof(g_cam_jpeg));
            CHECK(std::memcmp(g_reasm, g_cam_jpeg,
                              sizeof(g_cam_jpeg)) == 0);
            CHECK(tr.found_event && tr.evt_stream == stream_id &&
                  tr.evt_sent == sizeof(g_cam_jpeg) &&
                  tr.evt_status == 0u && tr.evt_crc == crc);
        }
        const uint32_t s6 = seq++;
        dispatch_req(disp, sess, RpcCmd::CamBusReset, s6);
        CHECK(find_resp(g_link, RpcCmd::CamBusReset, s6, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::Ok && camera.stats().bus_resets == 1u);
        cam.fail_reset = true;
        const uint32_t s7 = seq++;
        dispatch_req(disp, sess, RpcCmd::CamBusReset, s7);
        CHECK(find_resp(g_link, RpcCmd::CamBusReset, s7, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::I2cTimeout);
        cam.fail_reset = false;
    }

    /* ---------------- 0x05xx SDIO / TF ---------------- */
    {
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::SdInfo, s);
        const uint8_t* pl = find_resp(g_link, RpcCmd::SdInfo, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 12u);
        if (pl != nullptr && plen == 12u) {
            CHECK(pl[0] == 1u && pl[1] == 1u);
            CHECK(bk::utils::rd32_le(pl + 4) == 1024u * 1024u);
            CHECK(bk::utils::rd32_le(pl + 8) == 512u * 1024u);
        }
        const uint8_t dir[] = {'/'};
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::SdList, s2, dir, 1u);
        pl = find_resp(g_link, RpcCmd::SdList, s2, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 2u + 2u * 72u);
        if (pl != nullptr && plen == 2u + 2u * 72u) {
            CHECK(bk::utils::rd16_le(pl + 0) == 2u);
            CHECK(std::strcmp(reinterpret_cast<const char*>(pl + 2),
                              "DCIM") == 0);
            CHECK(pl[2 + 68] == 1u);
            CHECK(std::strcmp(reinterpret_cast<const char*>(pl + 2 + 72),
                              "test.bin") == 0);
            CHECK(bk::utils::rd32_le(pl + 2 + 72 + 64) == 1300u);
            CHECK(pl[2 + 72 + 68] == 0u);
        }
        for (size_t i = 0; i < sizeof(g_sd_payload); ++i) {
            g_sd_payload[i] = static_cast<uint8_t>((i * 11u + 5u) & 0xFFu);
        }
        const uint32_t sd_len = 1300u;
        storage.set_file("/test.bin", g_sd_payload, sd_len);
        storage.read_calls = 0;
        const char* path = "/test.bin";
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::SdReadFile, s3,
                     reinterpret_cast<const uint8_t*>(path),
                     static_cast<uint16_t>(std::strlen(path)));
        pl = find_resp(g_link, RpcCmd::SdReadFile, s3, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 12u);
        if (pl != nullptr && plen == 12u) {
            const uint32_t stream_id = bk::utils::rd32_le(pl + 0);
            CHECK(bk::utils::rd32_le(pl + 4) == sd_len);
            CHECK(bk::utils::rd32_le(pl + 8) == 0u);
            TransferResult tr =
                collect_transfer(g_link, RpcCmd::SdReadFile, s3);
            CHECK(tr.len == sd_len && tr.chunk_count == 2u && tr.saw_sof &&
                  tr.saw_eof);
            CHECK(tr.stream_id == stream_id && tr.total_len == sd_len);
            CHECK(std::memcmp(g_reasm, g_sd_payload, sd_len) == 0);
            CHECK(tr.found_event && tr.evt_stream == stream_id &&
                  tr.evt_sent == sd_len && tr.evt_status == 0u &&
                  tr.evt_crc == bk::utils::crc32(g_reasm, sd_len));
        }
        CHECK(storage.read_calls == 2);
        const char* missing = "/nope";
        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::SdReadFile, s4,
                     reinterpret_cast<const uint8_t*>(missing),
                     static_cast<uint16_t>(std::strlen(missing)));
        CHECK(find_resp(g_link, RpcCmd::SdReadFile, s4, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::Fs);
        const uint32_t s5 = seq++;
        dispatch_req(disp, sess, RpcCmd::SdReadFile, s5, nullptr, 0u);
        CHECK(find_resp(g_link, RpcCmd::SdReadFile, s5, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::BadArg);
        storage.mounted = false;
        const uint32_t s6 = seq++;
        dispatch_req(disp, sess, RpcCmd::SdReadFile, s6,
                     reinterpret_cast<const uint8_t*>(path),
                     static_cast<uint16_t>(std::strlen(path)));
        CHECK(find_resp(g_link, RpcCmd::SdReadFile, s6, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::NoCard);
        storage.mounted = true;

        storage.delete_calls = 0;
        const uint32_t s7 = seq++;
        dispatch_req(disp, sess, RpcCmd::SdDelete, s7,
                     reinterpret_cast<const uint8_t*>(path),
                     static_cast<uint16_t>(std::strlen(path)));
        CHECK(find_resp(g_link, RpcCmd::SdDelete, s7, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok && storage.delete_calls == 1);
        uint32_t sz_after = 99u;
        CHECK(storage.file_size(path, sz_after) == RpcStatus::Ok &&
              sz_after == 0u);

        storage.write_calls = 0;
        const char* sd_path = "/DCIM/shot.jpg";
        const uint32_t s8 = seq++;
        dispatch_req(disp, sess, RpcCmd::SdCapture, s8,
                     reinterpret_cast<const uint8_t*>(sd_path),
                     static_cast<uint16_t>(std::strlen(sd_path)));
        pl = find_resp(g_link, RpcCmd::SdCapture, s8, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 88u);
        if (pl != nullptr && plen == 88u) {
            CHECK(std::strcmp(reinterpret_cast<const char*>(pl + 24),
                              sd_path) == 0);
            CHECK(bk::utils::rd32_le(pl + 12) == sizeof(g_cam_jpeg));
            CHECK(bk::utils::rd32_le(pl + 16) ==
                  bk::utils::crc32(g_cam_jpeg, sizeof(g_cam_jpeg)));
        }
        CHECK(storage.write_calls == 1 &&
              std::strcmp(storage.written_path, sd_path) == 0);
        CHECK(storage.written_len == sizeof(g_cam_jpeg) &&
              std::memcmp(storage.written, g_cam_jpeg,
                          sizeof(g_cam_jpeg)) == 0);
        storage.mounted = false;
        const uint32_t s9 = seq++;
        dispatch_req(disp, sess, RpcCmd::SdCapture, s9,
                     reinterpret_cast<const uint8_t*>(sd_path),
                     static_cast<uint16_t>(std::strlen(sd_path)));
        CHECK(find_resp(g_link, RpcCmd::SdCapture, s9, st, plen) !=
              nullptr);
        CHECK(st == RpcStatus::NoCard);
        storage.mounted = true;

        /* SdWriteFile round-trip */
        const uint8_t wdata[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        uint8_t wreq[16 + sizeof(wdata)];
        const char* wpath = "/probe.bin";
        const size_t wplen = std::strlen(wpath) + 1u;
        std::memcpy(wreq, wpath, wplen);
        std::memcpy(wreq + wplen, wdata, sizeof(wdata));
        const uint32_t s10 = seq++;
        dispatch_req(disp, sess, RpcCmd::SdWriteFile, s10, wreq,
                     static_cast<uint16_t>(wplen + sizeof(wdata)));
        pl = find_resp(g_link, RpcCmd::SdWriteFile, s10, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 8u);
        if (pl != nullptr && plen == 8u) {
            CHECK(bk::utils::rd32_le(pl + 0) == sizeof(wdata));
            CHECK(bk::utils::rd32_le(pl + 4) ==
                  bk::utils::crc32(wdata, sizeof(wdata)));
        }
        CHECK(std::strcmp(storage.written_path, wpath) == 0 &&
              storage.written_len == sizeof(wdata) &&
              std::memcmp(storage.written, wdata, sizeof(wdata)) == 0);
    }

    /* ---------------- 0x02xx OTA ---------------- */
    for (size_t i = 0; i < sizeof(g_payload); ++i) {
        g_payload[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
    }
    const uint32_t rbl_total = build_rbl(
        g_rbl, sizeof(g_rbl), g_payload, sizeof(g_payload), "0.2.1");
    {
        RpcStatus st = RpcStatus::BadArg;
        uint16_t plen = 0u;
        const uint32_t s = seq++;
        dispatch_req(disp, sess, RpcCmd::OtaStatus, s);
        const uint8_t* pl = find_resp(g_link, RpcCmd::OtaStatus, s, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 44u);
        if (pl != nullptr && plen == 44u) {
            CHECK(pl[0] == 0u && pl[1] == 0u && pl[2] == 0u && pl[3] == 0u);
            CHECK(bk::utils::rd32_le(pl + 16) == bk::config::kOtaDlSize);
            CHECK(std::strcmp(reinterpret_cast<const char*>(pl + 20),
                              BK_FW_VERSION) == 0);
        }
        uint8_t begin[4];
        bk::utils::wr32_le(begin, rbl_total);
        const uint32_t s2 = seq++;
        dispatch_req(disp, sess, RpcCmd::OtaBegin, s2, begin, 4u);
        CHECK(find_resp(g_link, RpcCmd::OtaBegin, s2, st, plen) != nullptr);
        CHECK(st == RpcStatus::ForbiddenDangerous);
        const uint32_t s3 = seq++;
        dispatch_req(disp, sess, RpcCmd::OtaBegin, s3, begin, 4u, true);
        pl = find_resp(g_link, RpcCmd::OtaBegin, s3, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 8u);
        if (pl != nullptr && plen == 8u) {
            CHECK(bk::utils::rd32_le(pl + 0) == rbl_total);
            CHECK(bk::utils::rd32_le(pl + 4) == bk::config::kOtaDlSize);
        }
        /* Stream RBL in chunks through RPC OTA_CHUNK frames. */
        uint8_t chunk_payload[16 + 512];
        for (uint32_t off = 0u; off < rbl_total;) {
            const uint32_t remain = rbl_total - off;
            const uint16_t take =
                static_cast<uint16_t>(remain > 512u ? 512u : remain);
            uint8_t cflags = 0u;
            if (off == 0u) cflags |= bk::core::kRpcChunkFlagSof;
            if (off + take >= rbl_total) cflags |= bk::core::kRpcChunkFlagEof;
            uint16_t cplen = 0u;
            CHECK(bk::core::encode_chunk_payload(
                      0x1234u, rbl_total, off, cflags, g_rbl + off, take,
                      chunk_payload, sizeof(chunk_payload), &cplen) ==
                  RpcStatus::Ok);
            const uint32_t cs = seq++;
            dispatch_req(disp, sess, RpcCmd::OtaChunk, cs, chunk_payload,
                         cplen, true, false, nullptr, 0u, 0u,
                         bk::core::kRpcTypeChunk);
            pl = find_resp(g_link, RpcCmd::OtaChunk, cs, st, plen);
            CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 8u);
            if (pl != nullptr && plen == 8u) {
                CHECK(bk::utils::rd32_le(pl + 0) == off);
                CHECK(bk::utils::rd32_le(pl + 4) == off + take);
            }
            off += take;
        }
        for (size_t i = 0; i < 96u; ++i) {
            CHECK(g_flash[bk::config::kOtaDlBase + i] == 0xFFu);
        }
        const uint32_t s4 = seq++;
        dispatch_req(disp, sess, RpcCmd::OtaCommit, s4, nullptr, 0u, true);
        pl = find_resp(g_link, RpcCmd::OtaCommit, s4, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 24u);
        if (pl != nullptr && plen == 24u) {
            CHECK(std::strcmp(reinterpret_cast<const char*>(pl), "0.2.1") ==
                  0);
        }
        CHECK(disp.pending_reboot());
        CHECK(disp.take_pending_reboot());
        CHECK(std::memcmp(g_flash + bk::config::kOtaDlBase, g_rbl,
                          rbl_total) == 0);
        CHECK(bg.state().ota_state == bk::core::BootOtaState::PendingConfirm);
        CHECK(std::strcmp(bg.state().pending_ver, "0.2.1") == 0);
        const uint32_t s5 = seq++;
        dispatch_req(disp, sess, RpcCmd::OtaStatus, s5);
        pl = find_resp(g_link, RpcCmd::OtaStatus, s5, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 44u);
        if (pl != nullptr && plen == 44u) {
            CHECK(pl[0] == static_cast<uint8_t>(bk::core::OtaState::Verified));
            CHECK(pl[1] ==
                  static_cast<uint8_t>(bk::core::BootOtaState::PendingConfirm));
            CHECK(std::strcmp(reinterpret_cast<const char*>(pl + 20),
                              "0.2.1") == 0);
        }
        const uint32_t s6 = seq++;
        dispatch_req(disp, sess, RpcCmd::OtaAbort, s6);
        CHECK(find_resp(g_link, RpcCmd::OtaAbort, s6, st, plen) != nullptr);
        CHECK(st == RpcStatus::Ok);
        CHECK(g_flash[bk::config::kOtaDlBase] == 0xFFu);

        /* OTA_FROM_SD via storage driver + pending reboot. */
        storage.set_file(bk::config::kOtaUpdatePath, g_rbl, rbl_total);
        storage.read_calls = 0;
        const uint32_t s7 = seq++;
        dispatch_req(disp, sess, RpcCmd::OtaFromSd, s7);
        CHECK(find_resp(g_link, RpcCmd::OtaFromSd, s7, st, plen) != nullptr);
        CHECK(st == RpcStatus::ForbiddenDangerous);
        const uint32_t s8 = seq++;
        dispatch_req(disp, sess, RpcCmd::OtaFromSd, s8, nullptr, 0u, true);
        pl = find_resp(g_link, RpcCmd::OtaFromSd, s8, st, plen);
        CHECK(pl != nullptr && st == RpcStatus::Ok && plen == 24u);
        if (pl != nullptr && plen == 24u) {
            CHECK(std::strcmp(reinterpret_cast<const char*>(pl), "0.2.1") ==
                  0);
        }
        CHECK(disp.pending_reboot());
        CHECK(disp.take_pending_reboot());
        CHECK(storage.read_calls == 3);
        CHECK(std::memcmp(g_flash + bk::config::kOtaDlBase, g_rbl,
                          rbl_total) == 0);

        const char* missing_path = "/ota/missing.rbl";
        const uint32_t s9 = seq++;
        dispatch_req(disp, sess, RpcCmd::OtaFromSd, s9,
                     reinterpret_cast<const uint8_t*>(missing_path),
                     static_cast<uint16_t>(std::strlen(missing_path)), true);
        CHECK(find_resp(g_link, RpcCmd::OtaFromSd, s9, st, plen) != nullptr);
        CHECK(st == RpcStatus::Fs && plen == 4u && !disp.pending_reboot());
    }

    /* ---------------- emit_event + IEventSink adapter ---------------- */
    {
        g_link.count = 0u;
        const uint8_t ep[2] = {bk::config::kPinKeyMain, 1u};
        CHECK(disp.emit_event(sess, RpcCmd::EvtGpioChange, ep, 2u));
        uint16_t eplen = 0u;
        uint16_t est = 99u;
        const uint8_t* epl = find_event_payload(g_link, RpcCmd::EvtGpioChange,
                                                eplen, est);
        CHECK(epl != nullptr && eplen == 2u && est == 0u);
        if (epl != nullptr) {
            CHECK(epl[0] == bk::config::kPinKeyMain && epl[1] == 1u);
        }
        g_link.count = 0u;
        bk::protocol::RpcSessionEventSink sink(disp, sess);
        const uint8_t ep2[2] = {bk::config::kPinSdDetect, 1u};
        sink.emit(RpcCmd::EvtSdChange, ep2, 2u);
        epl = find_event_payload(g_link, RpcCmd::EvtSdChange, eplen, est);
        CHECK(epl != nullptr && eplen == 2u && est == 0u);
        if (epl != nullptr) {
            CHECK(epl[0] == bk::config::kPinSdDetect && epl[1] == 1u);
        }
        CHECK(!disp.emit_event(sess, RpcCmd::EvtBatteryLow, nullptr, 1u));
    }

    std::printf("[OK] RpcDispatcher end-to-end (all 0x00xx..0x05xx groups)\n");
}

void test_battery_curve_and_led() {
    using bk::utils::battery_led_off_ms;
    using bk::utils::battery_percent_from_mv;

    /* Discharge curve boundaries & midpoint. */
    CHECK(battery_percent_from_mv(1500u, false) == 0u);
    CHECK(battery_percent_from_mv(1612u, false) == 0u);
    CHECK(battery_percent_from_mv(2348u, false) == 5u);
    CHECK(battery_percent_from_mv(2452u, false) == 10u);
    CHECK(battery_percent_from_mv(2502u, false) == 20u);
    CHECK(battery_percent_from_mv(2582u, false) == 50u);
    CHECK(battery_percent_from_mv(2670u, false) == 80u);
    CHECK(battery_percent_from_mv(2740u, false) == 100u);
    CHECK(battery_percent_from_mv(2800u, false) == 100u);
    CHECK(battery_percent_from_mv(2522u, false) == 25u);

    /* Charge curve boundaries & midpoint. */
    CHECK(battery_percent_from_mv(2400u, true) == 0u);
    CHECK(battery_percent_from_mv(2500u, true) == 0u);
    CHECK(battery_percent_from_mv(2760u, true) == 5u);
    CHECK(battery_percent_from_mv(2805u, true) == 15u);
    CHECK(battery_percent_from_mv(2840u, true) == 40u);
    CHECK(battery_percent_from_mv(2875u, true) == 65u);
    CHECK(battery_percent_from_mv(2905u, true) == 88u);
    CHECK(battery_percent_from_mv(2924u, true) == 100u);
    CHECK(battery_percent_from_mv(3000u, true) == 100u);

    /* LED timing: 500 ms ON, 1000 ms OFF @ 100%, 200 ms OFF @ 20%. */
    CHECK(bk::utils::kBatteryLedOnMs == 500u);
    CHECK(bk::utils::kSafeModeLedOnMs == 80u);
    CHECK(bk::utils::kSafeModeLedOffMs == 80u);
    CHECK(battery_led_off_ms(100u) == 1000u);
    CHECK(battery_led_off_ms(50u) == 500u);
    CHECK(battery_led_off_ms(20u) == 200u);
    CHECK(battery_led_off_ms(5u) == 50u);
    CHECK(battery_led_off_ms(0u) == 50u);

    std::printf("[OK] Battery curve & LED blink timing\n");
}

static void test_battery_buffer_and_sleep_policy() {
    using bk::services::BatteryHistoryBuffer;
    using bk::services::BatterySample;
    using bk::services::ModeHoldDetector;
    using bk::services::SleepInputs;
    using bk::services::SleepPolicy;

    BatteryHistoryBuffer buf;
    CHECK(buf.empty() && buf.count() == 0u);
    for (uint32_t i = 0u; i < 40u; ++i) {
        buf.push(i * 30000u, static_cast<uint16_t>(2600u + i), (i % 2u) == 0u);
    }
    /* Capacity 32 keeps newest 32 samples (indices 8..39). */
    CHECK(buf.count() == BatteryHistoryBuffer::kCapacity);
    BatterySample s{};
    CHECK(buf.at(0u, s) && s.mv == 2608u && s.uptime_ms == 8u * 30000u);
    CHECK(buf.at(31u, s) && s.mv == 2639u);
    CHECK(!buf.at(32u, s));
    CHECK(buf.pop_front(10u) == 10u && buf.count() == 22u);
    CHECK(buf.at(0u, s) && s.mv == 2618u);
    buf.clear();
    CHECK(buf.empty() && buf.count() == 0u);

    /* ModeHoldDetector requires 3000 ms continuous hold and re-arms on release. */
    ModeHoldDetector det(3000u);
    CHECK(!det.update(true, 1000u));
    CHECK(!det.update(true, 3999u));
    CHECK(det.update(true, 4000u));
    CHECK(!det.update(true, 5000u)); /* does not refire while held */
    CHECK(!det.update(false, 5100u));
    CHECK(!det.update(true, 5200u));
    CHECK(det.update(true, 8200u));

    /* SleepPolicy gating and clamping. */
    SleepInputs in{};
    in.sleep_enabled = true;
    in.now_ms = 60000u;
    in.boot_ms = 0u;
    in.boot_grace_ms = 30000u;
    in.next_sample_ms = 90000u;
    in.next_push_ms = 600000u;
    CHECK(SleepPolicy::can_sleep(in));
    CHECK(SleepPolicy::next_sleep_ms(in, 30000u) == 30000u);

    in.next_sample_ms = 72000u;
    CHECK(SleepPolicy::next_sleep_ms(in, 30000u) == 12000u);

    in.safe_mode = true;
    CHECK(!SleepPolicy::can_sleep(in) && SleepPolicy::next_sleep_ms(in, 30000u) == 0u);
    in.safe_mode = false;
    in.ota_receiving = true;
    CHECK(!SleepPolicy::can_sleep(in));
    in.ota_receiving = false;
    in.stream_active = true;
    CHECK(!SleepPolicy::can_sleep(in));
    in.stream_active = false;
    in.mode_key_held = true;
    CHECK(!SleepPolicy::can_sleep(in));
    in.mode_key_held = false;
    in.rpc_hold_until_ms = 70000u;
    CHECK(!SleepPolicy::can_sleep(in));
    in.rpc_hold_until_ms = 0u;
    in.mode_wake_hold_until_ms = 62000u;
    CHECK(!SleepPolicy::can_sleep(in));
    in.mode_wake_hold_until_ms = 0u;
    in.now_ms = 20000u; /* inside boot grace */
    CHECK(!SleepPolicy::can_sleep(in));

    /* SafeMode enter/exit + RpcCmd::SafeModeSet. */
    bk::services::BootGuardService bg;
    bg.init(nullptr);
    CHECK(!bg.is_safe_mode());
    bg.enter_safe_mode(bk::core::kSafeFlagManual);
    CHECK(bg.is_safe_mode());
    CHECK((bg.state().safe_mode_flags & bk::core::kSafeFlagManual) != 0u);
    bg.exit_safe_mode();
    CHECK(!bg.is_safe_mode());

    bk::protocol::RpcDispatcher disp;
    bk::protocol::DispatcherDeps deps{};
    deps.boot_guard = &bg;
    disp.init(deps);
    g_link.count = 0u;
    bk::protocol::RpcSession sess{};
    disp.init_session(sess, "tcp", true, link_send, &g_link);
    uint8_t frame[64];
    size_t flen = 0u;
    const uint8_t on_pl[1] = {1u};
    CHECK(bk::core::encode_frame(bk::core::kRpcTypeReq,
                                 bk::core::to_u16(RpcCmd::SafeModeSet), 0u, 11u,
                                 on_pl, 1u, nullptr, 0u, 0u, frame, sizeof(frame),
                                 &flen) == RpcStatus::Ok);
    bk::core::FrameView view{};
    CHECK(bk::core::decode_frame(frame, flen, nullptr, 0u, 0u, &view, false) ==
          RpcStatus::Ok);
    disp.dispatch_frame(sess, frame, view);
    CHECK(bg.is_safe_mode());

    const uint8_t off_pl[1] = {0u};
    CHECK(bk::core::encode_frame(bk::core::kRpcTypeReq,
                                 bk::core::to_u16(RpcCmd::SafeModeSet), 0u, 12u,
                                 off_pl, 1u, nullptr, 0u, 0u, frame,
                                 sizeof(frame), &flen) == RpcStatus::Ok);
    CHECK(bk::core::decode_frame(frame, flen, nullptr, 0u, 0u, &view, false) ==
          RpcStatus::Ok);
    disp.dispatch_frame(sess, frame, view);
    CHECK(!bg.is_safe_mode());

    std::printf("[OK] BatteryHistoryBuffer / ModeHoldDetector / SleepPolicy / SafeModeSet\n");
}

static void test_http_push_helpers() {
    char buf[1024];
    const size_t gn = bk::services::build_http_get_request(
        "192.168.10.142", 8780u, "/api/v1/status", "tok123", buf, sizeof(buf));
    CHECK(gn > 0u);
    CHECK(std::strstr(buf, "GET /api/v1/status HTTP/1.1\r\n") != nullptr);
    CHECK(std::strstr(buf, "Authorization: Bearer tok123\r\n") != nullptr);
    CHECK(std::strstr(buf, "Connection: keep-alive\r\n") != nullptr);
    CHECK(std::strstr(buf, "Connection: close\r\n") == nullptr);

    const char* resp =
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n"
        "{\"status\":\"ok\",\"server_time_ms\":1797942903437}";
    CHECK(bk::services::http_response_is_2xx(resp, std::strlen(resp)));
    CHECK(!bk::services::http_response_is_2xx("HTTP/1.1 401 Unauthorized", 25u));
    uint64_t ts = 0u;
    CHECK(bk::services::parse_server_time_ms(resp, std::strlen(resp), ts));
    CHECK(ts == 1797942903437ULL);

    bk::services::BatterySample samples[2] = {
        {10000u, 2710u, 0u, 1u},
        {40000u, 2705u, 1u, 1u},
    };
    const size_t jn = bk::services::build_metrics_ingest_json(
        "cam-bk7252nl-01", samples, 2u, 1797942903437ULL, 70000u, buf,
        sizeof(buf));
    CHECK(jn > 0u);
    CHECK(std::strstr(buf, "\"device_id\":\"cam-bk7252nl-01\"") != nullptr);
    CHECK(std::strstr(buf, "\"ts\":1797942843437") != nullptr);
    CHECK(std::strstr(buf, "\"ts\":1797942873437") != nullptr);

    bk::services::CameraPushMeta meta{};
    meta.device_id = "cam-bk7252nl-01";
    meta.fw_version = "0.6.0";
    meta.ip_str = "192.168.10.143";
    meta.battery_mv = 2705u;
    meta.charging = false;
    meta.safe_mode = false;
    meta.rssi = -42;
    meta.free_heap = 330000u;
    meta.capture_ms = 210u;
    const size_t hn = bk::services::build_camera_push_headers(
        "192.168.10.142", 8780u, "/api/v1/camera/push", "tok123", 12345u, meta,
        buf, sizeof(buf));
    CHECK(hn > 0u);
    CHECK(std::strstr(buf, "X-Camera-FW: 0.6.0\r\n") != nullptr);
    CHECK(std::strstr(buf, "X-Camera-Battery-MV: 2705\r\n") != nullptr);
    CHECK(std::strstr(buf, "Content-Length: 12345\r\n") != nullptr);
    CHECK(std::strstr(buf, "X-Camera-IR-Used") == nullptr);
    CHECK(std::strstr(buf, "Connection: keep-alive\r\n") != nullptr);

    /* Real GC0312 canonical 628-byte JPEG header regression fixture. */
    static const uint8_t hdr628[628] = {
        0xFFu, 0xD8u, 0xFFu, 0xE0u, 0x00u, 0x10u, 0x4Au, 0x46u, 0x49u, 0x46u, 0x00u, 0x01u, 0x01u, 0x00u, 0x02u, 0x80u,
        0x01u, 0xE0u, 0x00u, 0x00u, 0xFFu, 0xC0u, 0x00u, 0x11u, 0x08u, 0x01u, 0xE0u, 0x02u, 0x80u, 0x03u, 0x01u, 0x21u,
        0x00u, 0x02u, 0x11u, 0x01u, 0x03u, 0x11u, 0x01u, 0xFFu, 0xDBu, 0x00u, 0x43u, 0x00u, 0x14u, 0x0Eu, 0x0Fu, 0x12u,
        0x0Fu, 0x0Du, 0x14u, 0x12u, 0x10u, 0x12u, 0x17u, 0x15u, 0x14u, 0x18u, 0x1Eu, 0x32u, 0x21u, 0x1Eu, 0x1Cu, 0x1Cu,
        0x1Eu, 0x3Du, 0x2Cu, 0x2Eu, 0x24u, 0x32u, 0x49u, 0x40u, 0x4Cu, 0x4Bu, 0x47u, 0x40u, 0x46u, 0x45u, 0x50u, 0x5Au,
        0x73u, 0x62u, 0x50u, 0x55u, 0x6Du, 0x56u, 0x45u, 0x46u, 0x64u, 0x88u, 0x65u, 0x6Du, 0x77u, 0x7Bu, 0x81u, 0x82u,
        0x81u, 0x4Eu, 0x60u, 0x8Du, 0x97u, 0x8Cu, 0x7Du, 0x96u, 0x73u, 0x7Eu, 0x81u, 0x7Cu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
        0xDBu, 0x00u, 0x43u, 0x01u, 0x15u, 0x17u, 0x17u, 0x1Eu, 0x1Au, 0x1Eu, 0x3Bu, 0x21u, 0x21u, 0x3Bu, 0x7Cu, 0x53u,
        0x46u, 0x53u, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu,
        0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu,
        0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu,
        0x7Cu, 0x7Cu, 0x7Cu, 0x7Cu, 0xFFu, 0xC4u, 0x00u, 0x1Fu, 0x00u, 0x00u, 0x01u, 0x05u, 0x01u, 0x01u, 0x01u, 0x01u,
        0x01u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u,
        0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu, 0xFFu, 0xC4u, 0x00u, 0x1Fu, 0x01u, 0x00u, 0x03u, 0x01u, 0x01u, 0x01u, 0x01u,
        0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u,
        0x06u, 0x07u, 0x08u, 0x09u, 0x0Au, 0x0Bu, 0xFFu, 0xC4u, 0x00u, 0xB5u, 0x10u, 0x00u, 0x02u, 0x01u, 0x03u, 0x03u,
        0x02u, 0x04u, 0x03u, 0x05u, 0x05u, 0x04u, 0x04u, 0x00u, 0x00u, 0x01u, 0x7Du, 0x01u, 0x02u, 0x03u, 0x00u, 0x04u,
        0x11u, 0x05u, 0x12u, 0x21u, 0x31u, 0x41u, 0x06u, 0x13u, 0x51u, 0x61u, 0x07u, 0x22u, 0x71u, 0x14u, 0x32u, 0x81u,
        0x91u, 0xA1u, 0x08u, 0x23u, 0x42u, 0xB1u, 0xC1u, 0x15u, 0x52u, 0xD1u, 0xF0u, 0x24u, 0x33u, 0x62u, 0x72u, 0x82u,
        0x09u, 0x0Au, 0x16u, 0x17u, 0x18u, 0x19u, 0x1Au, 0x25u, 0x26u, 0x27u, 0x28u, 0x29u, 0x2Au, 0x34u, 0x35u, 0x36u,
        0x37u, 0x38u, 0x39u, 0x3Au, 0x43u, 0x44u, 0x45u, 0x46u, 0x47u, 0x48u, 0x49u, 0x4Au, 0x53u, 0x54u, 0x55u, 0x56u,
        0x57u, 0x58u, 0x59u, 0x5Au, 0x63u, 0x64u, 0x65u, 0x66u, 0x67u, 0x68u, 0x69u, 0x6Au, 0x73u, 0x74u, 0x75u, 0x76u,
        0x77u, 0x78u, 0x79u, 0x7Au, 0x83u, 0x84u, 0x85u, 0x86u, 0x87u, 0x88u, 0x89u, 0x8Au, 0x92u, 0x93u, 0x94u, 0x95u,
        0x96u, 0x97u, 0x98u, 0x99u, 0x9Au, 0xA2u, 0xA3u, 0xA4u, 0xA5u, 0xA6u, 0xA7u, 0xA8u, 0xA9u, 0xAAu, 0xB2u, 0xB3u,
        0xB4u, 0xB5u, 0xB6u, 0xB7u, 0xB8u, 0xB9u, 0xBAu, 0xC2u, 0xC3u, 0xC4u, 0xC5u, 0xC6u, 0xC7u, 0xC8u, 0xC9u, 0xCAu,
        0xD2u, 0xD3u, 0xD4u, 0xD5u, 0xD6u, 0xD7u, 0xD8u, 0xD9u, 0xDAu, 0xE1u, 0xE2u, 0xE3u, 0xE4u, 0xE5u, 0xE6u, 0xE7u,
        0xE8u, 0xE9u, 0xEAu, 0xF1u, 0xF2u, 0xF3u, 0xF4u, 0xF5u, 0xF6u, 0xF7u, 0xF8u, 0xF9u, 0xFAu, 0xFFu, 0xC4u, 0x00u,
        0xB5u, 0x11u, 0x00u, 0x02u, 0x01u, 0x02u, 0x04u, 0x04u, 0x03u, 0x04u, 0x07u, 0x05u, 0x04u, 0x04u, 0x00u, 0x01u,
        0x02u, 0x77u, 0x00u, 0x01u, 0x02u, 0x03u, 0x11u, 0x04u, 0x05u, 0x21u, 0x31u, 0x06u, 0x12u, 0x41u, 0x51u, 0x07u,
        0x61u, 0x71u, 0x13u, 0x22u, 0x32u, 0x81u, 0x08u, 0x14u, 0x42u, 0x91u, 0xA1u, 0xB1u, 0xC1u, 0x09u, 0x23u, 0x33u,
        0x52u, 0xF0u, 0x15u, 0x62u, 0x72u, 0xD1u, 0x0Au, 0x16u, 0x24u, 0x34u, 0xE1u, 0x25u, 0xF1u, 0x17u, 0x18u, 0x19u,
        0x1Au, 0x26u, 0x27u, 0x28u, 0x29u, 0x2Au, 0x35u, 0x36u, 0x37u, 0x38u, 0x39u, 0x3Au, 0x43u, 0x44u, 0x45u, 0x46u,
        0x47u, 0x48u, 0x49u, 0x4Au, 0x53u, 0x54u, 0x55u, 0x56u, 0x57u, 0x58u, 0x59u, 0x5Au, 0x63u, 0x64u, 0x65u, 0x66u,
        0x67u, 0x68u, 0x69u, 0x6Au, 0x73u, 0x74u, 0x75u, 0x76u, 0x77u, 0x78u, 0x79u, 0x7Au, 0x82u, 0x83u, 0x84u, 0x85u,
        0x86u, 0x87u, 0x88u, 0x89u, 0x8Au, 0x92u, 0x93u, 0x94u, 0x95u, 0x96u, 0x97u, 0x98u, 0x99u, 0x9Au, 0xA2u, 0xA3u,
        0xA4u, 0xA5u, 0xA6u, 0xA7u, 0xA8u, 0xA9u, 0xAAu, 0xB2u, 0xB3u, 0xB4u, 0xB5u, 0xB6u, 0xB7u, 0xB8u, 0xB9u, 0xBAu,
        0xC2u, 0xC3u, 0xC4u, 0xC5u, 0xC6u, 0xC7u, 0xC8u, 0xC9u, 0xCAu, 0xD2u, 0xD3u, 0xD4u, 0xD5u, 0xD6u, 0xD7u, 0xD8u,
        0xD9u, 0xDAu, 0xE2u, 0xE3u, 0xE4u, 0xE5u, 0xE6u, 0xE7u, 0xE8u, 0xE9u, 0xEAu, 0xF2u, 0xF3u, 0xF4u, 0xF5u, 0xF6u,
        0xF7u, 0xF8u, 0xF9u, 0xFAu, 0xFFu, 0xFFu, 0xFFu, 0xDAu, 0x00u, 0x0Cu, 0x03u, 0x01u, 0x00u, 0x02u, 0x11u, 0x03u,
        0x11u, 0x00u, 0x3Fu, 0x00u
    };
    uint8_t jpg[1024];
    std::memcpy(jpg, hdr628, sizeof(hdr628));
    size_t pos = sizeof(hdr628);
    for (size_t i = 0; i < 300; ++i) jpg[pos++] = 0x40u;
    jpg[pos++] = 0xFFu; jpg[pos++] = 0x00u; /* byte-stuffed entropy */
    jpg[pos++] = 0xFFu; jpg[pos++] = 0xFFu; /* fill bytes before EOI */
    jpg[pos++] = 0xFFu; jpg[pos++] = 0xD9u;
    CHECK(bk::services::camera_jpeg_is_valid(jpg, pos));

    /* Duplicate previous 4-byte word at header offset 268 (bad Huffman bug). */
    jpg[268] = jpg[264]; jpg[269] = jpg[265];
    jpg[270] = jpg[266]; jpg[271] = jpg[267];
    CHECK(!bk::services::camera_jpeg_is_valid(jpg, pos));
    std::memcpy(jpg, hdr628, sizeof(hdr628));

    /* Duplicate word inside AC Huffman table at offset 392. */
    jpg[392] = jpg[388]; jpg[393] = jpg[389];
    jpg[394] = jpg[390]; jpg[395] = jpg[391];
    CHECK(!bk::services::camera_jpeg_is_valid(jpg, pos));
    std::memcpy(jpg, hdr628, sizeof(hdr628));

    /* Stray restart marker inside non-restart entropy stream. */
    jpg[700] = 0xFFu; jpg[701] = 0xD0u;
    CHECK(!bk::services::camera_jpeg_is_valid(jpg, pos));
    std::memcpy(jpg, hdr628, sizeof(hdr628));

    /* Truncated EOI is rejected. */
    CHECK(!bk::services::camera_jpeg_is_valid(jpg, pos - 1u));

    std::printf("[OK] HTTP push & metrics JSON helpers\n");
}

struct MemDisk {
    static constexpr uint32_t kSectors = 128u;
    uint8_t sec[kSectors][512]{};
    bool fail_fat_reads = false;
    uint32_t read_calls = 0u;

    static bool rd(uint32_t lba, uint8_t* buf, void* ctx) {
        auto* d = static_cast<MemDisk*>(ctx);
        ++d->read_calls;
        if (lba >= kSectors) return false;
        if (d->fail_fat_reads && lba >= 2u && lba < 4u) return false;
        std::memcpy(buf, d->sec[lba], 512u);
        return true;
    }

    static bool wr(uint32_t lba, const uint8_t* buf, void* ctx) {
        auto* d = static_cast<MemDisk*>(ctx);
        if (lba >= kSectors) return false;
        std::memcpy(d->sec[lba], buf, 512u);
        return true;
    }

    static void sync(void*) {}
};

static void test_fat32_fs_rw_and_io_abort() {
    static MemDisk disk{};
    disk = MemDisk{};

    /* Minimal valid FAT32 BPB at sector 0: 2 reserved, 1 FAT (2 sectors),
     * 1 sec/cluster, root cluster = 2, FSInfo at sector 1. */
    uint8_t* bpb = disk.sec[0];
    bk::utils::wr16_le(bpb + 11, 512u);
    bpb[13] = 1u;
    bk::utils::wr16_le(bpb + 14, 2u);
    bpb[16] = 1u;
    bk::utils::wr32_le(bpb + 32, MemDisk::kSectors);
    bk::utils::wr32_le(bpb + 36, 2u);
    bk::utils::wr32_le(bpb + 44, 2u);
    bk::utils::wr16_le(bpb + 48, 1u);
    bpb[510] = 0x55u;
    bpb[511] = 0xAAu;

    /* FSInfo at sector 1 */
    bk::utils::wr32_le(disk.sec[1] + 0, 0x41615252u);
    bk::utils::wr32_le(disk.sec[1] + 484, 0x61417272u);
    bk::utils::wr32_le(disk.sec[1] + 488, 120u);
    bk::utils::wr32_le(disk.sec[1] + 492, 3u);
    bk::utils::wr32_le(disk.sec[1] + 508, 0xAA550000u);

    /* FAT0 at sector 2: clusters 0, 1 reserved, cluster 2 = root EOC */
    bk::utils::wr32_le(disk.sec[2] + 0, 0x0FFFFFF8u);
    bk::utils::wr32_le(disk.sec[2] + 4, 0x0FFFFFFFu);
    bk::utils::wr32_le(disk.sec[2] + 8, 0x0FFFFFFFu);

    bk::drivers::Fat32Fs fs;
    fs.bind(&MemDisk::rd, &MemDisk::wr, &MemDisk::sync, &disk);
    CHECK(fs.mount() == RpcStatus::Ok && fs.is_mounted());

    const uint8_t msg[] = "BK7252N-SD-RW-CHECK-0123456789";
    CHECK(fs.write_file("/DCIM/TEST.TXT", msg, sizeof(msg) - 1u) ==
          RpcStatus::Ok);

    bk::core::SdFileEntry ents[4]{};
    size_t cnt = 0u;
    CHECK(fs.list("/DCIM", ents, 4u, cnt) == RpcStatus::Ok && cnt == 1u);
    if (cnt == 1u) {
        CHECK(std::strcmp(ents[0].name, "TEST.TXT") == 0);
        CHECK(ents[0].size == sizeof(msg) - 1u);
    }

    uint8_t rbuf[64]{};
    size_t rlen = 0u;
    CHECK(fs.read_file("/DCIM/TEST.TXT", 0u, rbuf, sizeof(rbuf), rlen) ==
          RpcStatus::Ok);
    CHECK(rlen == sizeof(msg) - 1u &&
          std::memcmp(rbuf, msg, sizeof(msg) - 1u) == 0);
    CHECK(fs.delete_file("/DCIM/TEST.TXT") == RpcStatus::Ok);
    cnt = 99u;
    CHECK(fs.list("/DCIM", ents, 4u, cnt) == RpcStatus::Ok && cnt == 0u);

    /* Ensure alloc_cluster aborts immediately on FAT read I/O error. */
    disk.fail_fat_reads = true;
    disk.read_calls = 0u;
    CHECK(fs.write_file("/FAILFAST.BIN", msg, 8u) == RpcStatus::Fs);
    CHECK(disk.read_calls <= 8u);

    std::printf("[OK] Fat32Fs R/W & fail-fast IO abort\n");
}

int main() {
    test_gc0312_and_board_config();
    test_storage_layout();
    test_crc_sha256();
    test_rpc_codec();
    test_config_service();
    test_boot_guard();
    test_log_service();
    test_ota_service();
    test_auth_service();
    test_monitor_service();
    test_camera_service();
    test_rpc_stream_rx();
    test_rpc_dispatcher();
    test_battery_curve_and_led();
    test_battery_buffer_and_sleep_policy();
    test_http_push_helpers();
    test_fat32_fs_rw_and_io_abort();

    if (g_failures != 0) {
        std::printf("FAILED: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("ALL HOST TESTS PASSED (%d checks)\n", g_checks);
    return 0;
}
