#include "../../../src/device_io_internal.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cfgmgr32.h>
#include <setupapi.h>
#include <initguid.h>
#include <devpkey.h>

#include <algorithm>
#include <array>
#include <utility>

namespace huxerui::deviceio::detail {
namespace {

using Code = DeviceErrorCode;
using BackendResult = DeviceResult<std::unique_ptr<SerialBackend>>;
using EntryResult = DeviceResult<std::vector<DeviceEntry>>;

constexpr GUID com_port_interface{0x86e0d1e0, 0x8089, 0x11d0, {0x9c, 0xe4, 0x08, 0x00, 0x3e, 0x30, 0x1f, 0x73}};

DeviceError WindowsError(DWORD status, const char* operation, bool opening = false) {
  Code code = Code::Io;
  switch (status) {
    case ERROR_ACCESS_DENIED: code = Code::PermissionDenied; break;
    case ERROR_SHARING_VIOLATION:
    case ERROR_BUSY: code = Code::Busy; break;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_NO_SUCH_DEVICE:
    case ERROR_INVALID_HANDLE: code = Code::Disconnected; break;
    case ERROR_NOT_SUPPORTED:
    case ERROR_INVALID_FUNCTION: code = Code::Unsupported; break;
    case ERROR_SEM_TIMEOUT: code = Code::Timeout; break;
    default: break;
  }
  std::string detail(operation);
  if (opening && status == ERROR_ACCESS_DENIED) detail += " (access denied or port already open)";
  return Error(code, detail + ": Win32 error " + std::to_string(status));
}

class Handle final {
public:
  explicit Handle(HANDLE handle) noexcept : handle_(handle) {}
  Handle(Handle&& other) noexcept : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE)) {}
  ~Handle() { if (*this) CloseHandle(handle_); }
  explicit operator bool() const noexcept { return handle_ && handle_ != INVALID_HANDLE_VALUE; }
  HANDLE Get() const noexcept { return handle_; }

private:
  HANDLE handle_;
};

struct DeviceList {
  HDEVINFO handle;
  ~DeviceList() { if (handle != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(handle); }
};

std::string Utf8(const std::wstring& value) {
  const auto size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
  std::string output(size, '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), output.data(), size, nullptr, nullptr);
  return output;
}

std::wstring PortName(HDEVINFO list, SP_DEVINFO_DATA& device) {
  const HKEY key = SetupDiOpenDevRegKey(list, &device, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_QUERY_VALUE);
  if (key == INVALID_HANDLE_VALUE) return {};
  std::array<wchar_t, 128> text{};
  DWORD size = static_cast<DWORD>(text.size() * sizeof(wchar_t));
  DWORD type = 0;
  const auto result = RegQueryValueExW(key, L"PortName", nullptr, &type, reinterpret_cast<BYTE*>(text.data()), &size);
  RegCloseKey(key);
  if (result != ERROR_SUCCESS || type != REG_SZ || size < sizeof(wchar_t)) return {};
  text.back() = L'\0';
  return text.data();
}

std::uint64_t LastArrival(DEVINST instance) {
  DEVPROPTYPE type = 0;
  FILETIME value{};
  ULONG size = sizeof(value);
  if (CM_Get_DevNode_PropertyW(instance, &DEVPKEY_Device_LastArrivalDate, &type,
                             reinterpret_cast<PBYTE>(&value), &size, 0) != CR_SUCCESS ||
      type != DEVPROP_TYPE_FILETIME) return 0;
  return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
}

struct SystemPort { std::wstring path; };

class WindowsSerial final : public SerialBackend {
public:
  WindowsSerial(Handle handle, std::string key) : handle_(std::move(handle)), attachment_key_(std::move(key)) {}

  DeviceResult<void> Configure(SerialSettings settings) override {
    if (settings.data_bits == 5 && settings.stop_bits == StopBits::Two) {
      return DeviceResult<void>::Failure(Error(Code::Unsupported, "The COM driver does not support two stop bits with five data bits"));
    }
    DCB desired{};
    desired.DCBlength = sizeof(desired);
    if (!GetCommState(handle_.Get(), &desired)) {
      return DeviceResult<void>::Failure(WindowsError(GetLastError(), "Querying the COM port configuration"));
    }
    desired.BaudRate = settings.baud_rate;
    desired.ByteSize = settings.data_bits;
    desired.Parity = settings.parity == Parity::None ? NOPARITY : (settings.parity == Parity::Odd ? ODDPARITY : EVENPARITY);
    desired.StopBits = settings.stop_bits == StopBits::One ? ONESTOPBIT : TWOSTOPBITS;
    desired.fBinary = TRUE;
    desired.fParity = settings.parity != Parity::None;
    desired.fOutxCtsFlow = FALSE;
    desired.fOutxDsrFlow = FALSE;
    desired.fDsrSensitivity = FALSE;
    desired.fOutX = FALSE;
    desired.fInX = FALSE;
    desired.fDtrControl = DTR_CONTROL_ENABLE;
    desired.fRtsControl = RTS_CONTROL_ENABLE;
    desired.fErrorChar = FALSE;
    desired.fNull = FALSE;
    desired.fAbortOnError = FALSE;
    if (!SetCommState(handle_.Get(), &desired)) {
      return DeviceResult<void>::Failure(WindowsError(GetLastError(), "Configuring the COM port"));
    }
    DCB applied{};
    applied.DCBlength = sizeof(applied);
    if (!GetCommState(handle_.Get(), &applied)) {
      return DeviceResult<void>::Failure(WindowsError(GetLastError(), "Verifying the COM port configuration"));
    }
    if (applied.BaudRate != desired.BaudRate || applied.ByteSize != desired.ByteSize ||
        applied.Parity != desired.Parity || applied.StopBits != desired.StopBits) {
      return DeviceResult<void>::Failure(Error(Code::Io, "The COM driver changed the requested settings"));
    }
    return DeviceResult<void>::Success();
  }

  ReadResult Read(std::size_t limit, Deadline deadline, std::stop_token stop) override {
    Bytes bytes(std::min<std::size_t>(limit, 64 * 1024));
    for (;;) {
      auto result = Transfer(bytes.data(), static_cast<DWORD>(bytes.size()), true, deadline, stop);
      if (result.error || result.bytes_transferred) {
        bytes.resize(result.bytes_transferred);
        return {std::move(bytes), std::move(result.error)};
      }
    }
  }

  WriteResult Write(const Bytes& bytes, Deadline deadline, std::stop_token stop) override {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 64 * 1024));
      auto result = Transfer(const_cast<std::byte*>(bytes.data() + offset), count, false, deadline, stop);
      offset += result.bytes_transferred;
      if (result.error) return {offset, result.count_exact, std::move(result.error)};
      if (result.bytes_transferred == 0) return {offset, true, Error(Code::Io, "The COM port made no write progress")};
    }
    return {offset, true, {}};
  }

private:
  WriteResult Transfer(std::byte* bytes, DWORD size, bool input, Deadline deadline, std::stop_token stop) const {
    if (stop.stop_requested()) return {0, true, TerminalError(Code::Closed)};
    if (Expired(deadline)) return {0, true, TerminalError(Code::Timeout)};
    Handle signal(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!signal) return {0, true, WindowsError(GetLastError(), "Creating the COM operation event")};
    OVERLAPPED operation{};
    operation.hEvent = signal.Get();
    DWORD bytes_transferred = 0;
    const BOOL immediate = input ? ReadFile(handle_.Get(), bytes, size, &bytes_transferred, &operation)
                                 : WriteFile(handle_.Get(), bytes, size, &bytes_transferred, &operation);
    if (immediate) return {bytes_transferred, true, {}};
    const auto launch = GetLastError();
    if (launch != ERROR_IO_PENDING) return {0, false, TransferError(launch, "Starting COM I/O")};

    std::optional<DeviceError> canceled;
    while (!canceled) {
      if (stop.stop_requested()) {
        canceled = TerminalError(Code::Closed);
      } else if (Expired(deadline)) {
        canceled = TerminalError(Code::Timeout);
      } else {
        const auto status = WaitForSingleObject(signal.Get(), PollMilliseconds(deadline, 25));
        if (status == WAIT_OBJECT_0) break;
        if (status == WAIT_FAILED) canceled = WindowsError(GetLastError(), "Waiting for COM I/O");
      }
    }
    if (canceled) CancelIoEx(handle_.Get(), &operation);
    if (GetOverlappedResult(handle_.Get(), &operation, &bytes_transferred, TRUE)) {
      return {bytes_transferred, true, std::move(canceled)};
    }
    auto failure = TransferError(GetLastError(), "Completing COM I/O");
    if (canceled && failure.code != Code::Disconnected) failure = std::move(*canceled);
    return {0, false, std::move(failure)};
  }

  DeviceError TransferError(DWORD status, const char* operation) const {
    auto failure = WindowsError(status, operation);
    if (failure.code == Code::Io) {
      auto current = EnumerateSystemSerial();
      if (current.Succeeded() && std::ranges::none_of(current.Value(), [&](const auto& item) {
            return item.key == attachment_key_;
          })) return TerminalError(Code::Disconnected);
    }
    return failure;
  }

  Handle handle_;
  std::string attachment_key_;
};

} // namespace

EntryResult EnumerateSystemSerial() {
  DeviceList list{SetupDiGetClassDevsW(&com_port_interface, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE)};
  if (list.handle == INVALID_HANDLE_VALUE) {
    return EntryResult::Failure(WindowsError(GetLastError(), "Enumerating COM ports"));
  }

  std::vector<DeviceEntry> entries;
  for (DWORD index = 0;; ++index) {
    SP_DEVICE_INTERFACE_DATA port_interface{};
    port_interface.cbSize = sizeof(port_interface);
    if (!SetupDiEnumDeviceInterfaces(list.handle, nullptr, &com_port_interface, index, &port_interface)) {
      if (GetLastError() == ERROR_NO_MORE_ITEMS) break;
      return EntryResult::Failure(WindowsError(GetLastError(), "Enumerating COM port interfaces"));
    }
    DWORD size = 0;
    SetupDiGetDeviceInterfaceDetailW(list.handle, &port_interface, nullptr, 0, &size, nullptr);
    if (size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
    auto storage = std::make_unique<std::byte[]>(size);
    auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(storage.get());
    detail->cbSize = sizeof(*detail);
    SP_DEVINFO_DATA device{};
    device.cbSize = sizeof(device);
    if (!SetupDiGetDeviceInterfaceDetailW(list.handle, &port_interface, detail, size, nullptr, &device)) continue;
    std::wstring path = detail->DevicePath;
    if (path.empty()) continue;
    auto name = PortName(list.handle, device);
    auto key = "serial/" + Utf8(path) + "/" + std::to_string(LastArrival(device.DevInst));
    auto display = name.empty() ? Utf8(path) : Utf8(name);
    entries.push_back({key, std::move(display), 0, 0, {}, key,
                      std::make_shared<SystemPort>(SystemPort{std::move(path)})});
  }
  std::ranges::sort(entries, {}, &DeviceEntry::name);
  return EntryResult::Success(std::move(entries));
}

BackendResult OpenSystemSerial(const DeviceEntry& entry) {
  const auto& port = *std::static_pointer_cast<SystemPort>(entry.platform);
  Handle handle(CreateFileW(port.path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  if (!handle) return BackendResult::Failure(WindowsError(GetLastError(), "Opening the COM port", true));
  auto current = EnumerateSystemSerial();
  if (!current.Succeeded()) return BackendResult::Failure(current.Error());
  if (std::ranges::none_of(current.Value(), [&](const auto& candidate) { return candidate.key == entry.key; })) {
    return BackendResult::Failure(TerminalError(Code::Disconnected));
  }
  COMMTIMEOUTS timeouts{};
  timeouts.ReadIntervalTimeout = MAXDWORD;
  timeouts.ReadTotalTimeoutMultiplier = MAXDWORD;
  timeouts.ReadTotalTimeoutConstant = MAXDWORD - 1;
  if (!SetCommTimeouts(handle.Get(), &timeouts)) {
    return BackendResult::Failure(WindowsError(GetLastError(), "Setting COM port timeouts"));
  }
  return BackendResult::Success(std::make_unique<WindowsSerial>(std::move(handle), entry.key));
}

} // namespace deviceio::detail
