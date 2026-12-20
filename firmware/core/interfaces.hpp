#ifndef BK_CORE_INTERFACES_HPP
#define BK_CORE_INTERFACES_HPP

#include <cstddef>
#include <cstdint>

#include "status.hpp"
#include "types.hpp"

namespace bk::core {

/* ---- Flash storage backend (raw 4 KiB sector operations) ---------------- */

class IFlashBackend {
   public:
    virtual ~IFlashBackend() = default;
    virtual RpcStatus read(uint32_t addr, uint8_t* out, uint32_t len) = 0;
    virtual RpcStatus erase_sector(uint32_t addr) = 0;
    virtual RpcStatus write(uint32_t addr, const uint8_t* data,
                            uint32_t len) = 0;
};

/* ---- GPIO / SARADC / I2C ------------------------------------------------- */

class IGpioDriver {
   public:
    virtual ~IGpioDriver() = default;
    virtual void init() = 0;
    virtual bool read_pin(uint8_t pin) = 0;
    virtual void write_pin(uint8_t pin, bool level) = 0;
};

class ISaradcDriver {
   public:
    virtual ~ISaradcDriver() = default;
    virtual void init() = 0;
    virtual bool read(uint8_t channel, BatteryReading& out) = 0;
};

class II2cDriver {
   public:
    virtual ~II2cDriver() = default;
    virtual void init() = 0;
    virtual bool probe(uint8_t addr7) = 0;
    virtual bool write_reg(uint8_t addr7, uint8_t reg, uint8_t value) = 0;
    virtual bool read_reg(uint8_t addr7, uint8_t reg, uint8_t* value) = 0;
};

/* ---- Camera ------------------------------------------------------------- */

class ICameraDriver {
   public:
    virtual ~ICameraDriver() = default;
    virtual void init() = 0;
    virtual RpcStatus probe(CameraInfo& info) = 0;
    virtual RpcStatus set_param(const CameraParam& param) = 0;
    /* Returns a pointer to the driver-owned JPEG frame buffer. */
    virtual RpcStatus capture(const uint8_t*& out_data, uint32_t& out_len,
                              CaptureMeta& out_meta) = 0;
    virtual RpcStatus bus_reset() = 0;
};

/* ---- SDIO / TF card storage --------------------------------------------- */

class IStorageDriver {
   public:
    virtual ~IStorageDriver() = default;
    virtual RpcStatus mount() = 0;
    virtual bool is_mounted() = 0;
    virtual RpcStatus info(SdInfo& out) = 0;
    virtual RpcStatus list(const char* dir, SdFileEntry* out,
                           size_t max_entries, size_t& out_count) = 0;
    virtual RpcStatus file_size(const char* path, uint32_t& out_size) = 0;
    virtual RpcStatus read_file(const char* path, uint32_t offset,
                                uint8_t* out, size_t len,
                                size_t& out_read) = 0;
    virtual RpcStatus write_file(const char* path, const uint8_t* data,
                                 size_t len) = 0;
    virtual RpcStatus delete_file(const char* path) = 0;
};

/* ---- Asynchronous events ------------------------------------------------- */

class IEventSink {
   public:
    virtual ~IEventSink() = default;
    virtual void emit(RpcCmd evt, const uint8_t* payload, size_t len) = 0;
};

/* ---- RPC transport ------------------------------------------------------ */

class ITransport {
   public:
    virtual ~ITransport() = default;
    virtual bool send_frame(const uint8_t* data, size_t len) = 0;
    virtual int recv_some(uint8_t* buf, size_t max_len) = 0;
    virtual bool is_connected() const = 0;
};

/* ---- Time source -------------------------------------------------------- */

class ITimeSource {
   public:
    virtual ~ITimeSource() = default;
    virtual uint32_t now_ms() = 0;
};

}  // namespace bk::core

#endif  // BK_CORE_INTERFACES_HPP
