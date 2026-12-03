#pragma once

#include <huxerui/deviceio.h>

#include <array>
#include <functional>
#include <map>
#include <mutex>
#include <stop_token>
#include <span>
#include <utility>

namespace huxerui::deviceio::detail {

using Clock = std::chrono::steady_clock;
using Deadline = std::optional<Clock::time_point>;

DeviceError Error(DeviceErrorCode code, std::string message);
DeviceError TerminalError(DeviceErrorCode code);
std::optional<DeviceError> ValidateSettings(const SerialSettings& settings);
std::optional<DeviceError> ValidateOptions(const IoOptions& options);
Deadline MakeDeadline(const IoOptions& options, Clock::time_point admitted);
bool Expired(Deadline deadline);
int PollMilliseconds(Deadline deadline, int ceiling);

struct DeviceEntry {
  std::string key;
  std::string name;
  std::uint16_t vendor_id = 0;
  std::uint16_t product_id = 0;
  std::optional<std::uint8_t> cdc_interface;
  std::string attachment_key;
  std::shared_ptr<void> platform;
};

class SerialBackend {
public:
  virtual ~SerialBackend() = default;
  virtual DeviceResult<void> Configure(SerialSettings settings) = 0;
  virtual ReadResult Read(std::size_t limit, Deadline deadline, std::stop_token stop) = 0;
  virtual WriteResult Write(const Bytes& bytes, Deadline deadline, std::stop_token stop) = 0;
};

class UsbBackend {
public:
  virtual ~UsbBackend() = default;
  virtual std::vector<UsbInterfaceInfo> Interfaces() const = 0;
  virtual DeviceResult<void> Claim(UsbInterfaceId interface) = 0;
  virtual ReadResult Read(UsbEndpointInfo endpoint, std::size_t limit, Deadline deadline, std::stop_token stop) = 0;
  virtual WriteResult Write(UsbEndpointInfo endpoint, std::span<const std::byte> bytes, Deadline deadline, std::stop_token stop) = 0;
  virtual ReadResult ControlIn(UsbControlSetup setup, std::uint16_t length, Deadline deadline, std::stop_token stop) = 0;
  virtual WriteResult ControlOut(UsbControlSetup setup, const Bytes& bytes, Deadline deadline, std::stop_token stop) = 0;
  virtual DeviceResult<std::pair<UsbInterfaceId, UsbInterfaceId>> CdcInterfaces(std::uint8_t control) const = 0;
};

using Removed = std::function<void(const std::string& attachment_key)>;

class UsbProvider {
public:
  virtual ~UsbProvider() = default;
  virtual void ObserveRemoval(Removed) {}
  virtual Task<DeviceResult<std::vector<DeviceEntry>>> Enumerate() = 0;
  virtual Task<DeviceResult<void>> RequestAccess(DeviceEntry entry) = 0;
  virtual Task<DeviceResult<std::unique_ptr<UsbBackend>>> Open(DeviceEntry entry, std::shared_ptr<void> reservation) = 0;
  virtual Task<DeviceResult<std::vector<DeviceEntry>>> EnumerateSerial();
};

inline constexpr char usb_provider_type[] = "DeviceIO/UsbProvider";

void RegisterUsbFactory(ApplicationContext& context);
std::shared_ptr<UsbProvider> MakeDesktopUsbProvider();
DeviceResult<std::vector<DeviceEntry>> EnumerateSystemSerial();
DeviceResult<std::unique_ptr<SerialBackend>> OpenSystemSerial(const DeviceEntry& entry);

#if defined(__ANDROID__) || defined(DEVICEIO_USB_BACKEND)
struct UsbPlatform;
std::shared_ptr<UsbPlatform> MakeUsbPlatform(bool system_discovery);
DeviceResult<std::unique_ptr<UsbBackend>> WrapUsbDevice(
    std::shared_ptr<UsbPlatform> platform, int fd, std::shared_ptr<void> descriptor_owner,
    std::shared_ptr<void> reservation);
#endif

DeviceResult<std::unique_ptr<SerialBackend>> OpenCdc(
    std::unique_ptr<UsbBackend> backend, std::uint8_t control);

} // namespace deviceio::detail
