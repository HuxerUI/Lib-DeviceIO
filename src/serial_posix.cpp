#include "device_io_internal.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if !defined(__ANDROID__) && (defined(__linux__) || (defined(__APPLE__) && TARGET_OS_OSX))

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <utility>

#if defined(__APPLE__)
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/IOSerialKeys.h>
#else
#include <filesystem>
#endif

namespace huxerui::deviceio::detail {
namespace {

using Code = DeviceErrorCode;
using BackendResult = DeviceResult<std::unique_ptr<SerialBackend>>;
using EntryResult = DeviceResult<std::vector<DeviceEntry>>;

DeviceError PosixError(int status, const char* operation) {
  auto code = Code::Io;
  switch (status) {
    case EACCES:
    case EPERM: code = Code::PermissionDenied; break;
    case EBUSY: code = Code::Busy; break;
    case ENOENT:
    case ENODEV:
    case ENXIO:
    case EIO: code = Code::Disconnected; break;
    case EINVAL:
    case ENOTTY: code = Code::Unsupported; break;
  }
  return Error(code, std::string(operation) + ": " + std::strerror(status));
}

class Fd final {
public:
  explicit Fd(int value) noexcept : value_(value) {}
  Fd(Fd&& other) noexcept : value_(std::exchange(other.value_, -1)) {}
  ~Fd() { if (value_ >= 0) close(value_); }
  int Get() const noexcept { return value_; }

private:
  int value_;
};

std::optional<speed_t> Speed(std::uint32_t baud) {
  switch (baud) {
    case 50: return B50;
    case 75: return B75;
    case 110: return B110;
    case 134: return B134;
    case 150: return B150;
    case 200: return B200;
    case 300: return B300;
    case 600: return B600;
    case 1200: return B1200;
    case 1800: return B1800;
    case 2400: return B2400;
    case 4800: return B4800;
    case 9600: return B9600;
    case 19200: return B19200;
    case 38400: return B38400;
    case 57600: return B57600;
    case 115200: return B115200;
    case 230400: return B230400;
#ifdef B460800
    case 460800: return B460800;
#endif
#ifdef B921600
    case 921600: return B921600;
#endif
    default: return {};
  }
}

class PosixSerial final : public SerialBackend {
public:
  explicit PosixSerial(Fd fd) : fd_(std::move(fd)) {}

  DeviceResult<void> Configure(SerialSettings settings) override {
    if (settings.data_bits == 5 && settings.stop_bits == StopBits::Two) {
      return DeviceResult<void>::Failure(Error(Code::Unsupported, "The serial driver does not offer two stop bits with five data bits"));
    }
    termios desired{};
    if (tcgetattr(fd_.Get(), &desired) != 0) return DeviceResult<void>::Failure(PosixError(errno, "tcgetattr"));
    const auto baud = Speed(settings.baud_rate);
    if (!baud) return DeviceResult<void>::Failure(Error(Code::Unsupported, "The system serial driver does not expose this baud rate"));
    cfmakeraw(&desired);
    desired.c_cflag &= ~(CSIZE | PARENB | PARODD | CSTOPB | CRTSCTS);
    desired.c_iflag &= ~(IXON | IXOFF | IXANY | INPCK);
    desired.c_cflag |= CLOCAL | CREAD;
    constexpr tcflag_t widths[] = {CS5, CS6, CS7, CS8};
    desired.c_cflag |= widths[settings.data_bits - 5];
    if (settings.parity != Parity::None) {
      desired.c_cflag |= PARENB;
      desired.c_iflag |= INPCK;
      if (settings.parity == Parity::Odd) desired.c_cflag |= PARODD;
    }
    if (settings.stop_bits == StopBits::Two) desired.c_cflag |= CSTOPB;
    desired.c_cc[VMIN] = 1;
    desired.c_cc[VTIME] = 0;
    if (cfsetispeed(&desired, *baud) != 0 || cfsetospeed(&desired, *baud) != 0) {
      return DeviceResult<void>::Failure(PosixError(errno, "Setting the serial baud rate"));
    }
    if (tcsetattr(fd_.Get(), TCSANOW, &desired) != 0) {
      auto error = PosixError(errno, "tcsetattr");
      if (error.code == Code::Unsupported) error.code = Code::Io;
      return DeviceResult<void>::Failure(std::move(error));
    }
    termios applied{};
    if (tcgetattr(fd_.Get(), &applied) != 0) return DeviceResult<void>::Failure(PosixError(errno, "Verifying the serial settings"));
    constexpr tcflag_t flags = CSIZE | PARENB | PARODD | CSTOPB;
    if ((applied.c_cflag & flags) != (desired.c_cflag & flags) ||
        cfgetispeed(&applied) != *baud || cfgetospeed(&applied) != *baud) {
      return DeviceResult<void>::Failure(Error(Code::Io, "The serial driver changed the requested settings"));
    }
    return DeviceResult<void>::Success();
  }

  ReadResult Read(std::size_t limit, Deadline deadline, std::stop_token stop) override {
    Bytes bytes(std::min<std::size_t>(limit, 64 * 1024));
    for (;;) {
      if (auto error = Wait(POLLIN, deadline, stop)) return {{}, std::move(error)};
      const auto count = read(fd_.Get(), bytes.data(), bytes.size());
      if (count > 0) {
        bytes.resize(static_cast<std::size_t>(count));
        return {std::move(bytes), {}};
      }
      if (count == 0 || errno == EAGAIN || errno == EINTR) continue;
      return {{}, PosixError(errno, "Reading the serial port")};
    }
  }

  WriteResult Write(const Bytes& bytes, Deadline deadline, std::stop_token stop) override {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      if (auto error = Wait(POLLOUT, deadline, stop)) return {offset, true, std::move(error)};
      const auto count = write(fd_.Get(), bytes.data() + offset, std::min<std::size_t>(bytes.size() - offset, 64 * 1024));
      if (count > 0) {
        offset += static_cast<std::size_t>(count);
      } else if (count < 0 && errno != EAGAIN && errno != EINTR) {
        return {offset, true, PosixError(errno, "Writing the serial port")};
      }
    }
    return {offset, true, {}};
  }

private:
  std::optional<DeviceError> Wait(short interest, Deadline deadline, std::stop_token stop) const {
    while (!stop.stop_requested()) {
      if (Expired(deadline)) return TerminalError(Code::Timeout);
      pollfd request{fd_.Get(), interest, 0};
      if (poll(&request, 1, PollMilliseconds(deadline, 25)) < 0) {
        if (errno == EINTR) continue;
        return PosixError(errno, "Waiting on the serial port");
      }
      if ((request.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) return TerminalError(Code::Disconnected);
      if ((request.revents & interest) != 0) return {};
    }
    return TerminalError(Code::Closed);
  }

  Fd fd_;
};

struct SystemPort { std::string path; };

#if defined(__APPLE__)
std::string CopyPath(io_service_t service) {
  CFTypeRef value = IORegistryEntryCreateCFProperty(service, CFSTR(kIOCalloutDeviceKey), kCFAllocatorDefault, 0);
  std::string path;
  if (value) {
    char buffer[1024]{};
    if (CFGetTypeID(value) == CFStringGetTypeID() &&
        CFStringGetCString(static_cast<CFStringRef>(value), buffer, sizeof(buffer), kCFStringEncodingUTF8)) path = buffer;
    CFRelease(value);
  }
  return path;
}
#endif

} // namespace

DeviceResult<std::vector<DeviceEntry>> EnumerateSystemSerial() {
  std::vector<DeviceEntry> entries;
#if defined(__APPLE__)
  io_iterator_t iterator = IO_OBJECT_NULL;
  const auto status = IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(kIOSerialBSDServiceValue), &iterator);
  if (status != KERN_SUCCESS) return EntryResult::Failure(Error(Code::Io, "IOKit could not enumerate serial devices"));
  for (io_service_t service; (service = IOIteratorNext(iterator)) != IO_OBJECT_NULL;) {
    auto path = CopyPath(service);
    std::uint64_t registry_id = 0;
    const auto identified = IORegistryEntryGetRegistryEntryID(service, &registry_id);
    IOObjectRelease(service);
    if (path.empty() || identified != KERN_SUCCESS) continue;
    auto key = "serial/" + std::to_string(registry_id);
    entries.push_back({key, path, 0, 0, {}, key, std::make_shared<SystemPort>(SystemPort{path})});
  }
  IOObjectRelease(iterator);
#else
  namespace fs = std::filesystem;
  std::error_code error;
  fs::directory_iterator entry("/sys/class/tty", error), end;
  if (error) return EntryResult::Failure(Error(Code::Io, "Cannot enumerate /sys/class/tty: " + error.message()));
  for (; entry != end; entry.increment(error)) {
    const auto device = entry->path();
    const auto name = device.filename().string();
    const auto path = "/dev/" + name;
    struct stat identity{};
    struct stat port{};
    if (!fs::exists(device / "device", error) || stat(device.c_str(), &identity) != 0 ||
        stat(path.c_str(), &port) != 0 || !S_ISCHR(port.st_mode)) continue;
    const auto key = "serial/" + name + "/" + std::to_string(identity.st_ino);
    entries.push_back({key, path, 0, 0, {}, key, std::make_shared<SystemPort>(SystemPort{path})});
  }
  if (error) return EntryResult::Failure(Error(Code::Io, "Cannot read the system serial port list: " + error.message()));
#endif
  std::ranges::sort(entries, {}, &DeviceEntry::name);
  return EntryResult::Success(std::move(entries));
}

BackendResult OpenSystemSerial(const DeviceEntry& entry) {
  const auto& port = *std::static_pointer_cast<SystemPort>(entry.platform);
  Fd fd(open(port.path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC));
  if (fd.Get() < 0) return BackendResult::Failure(PosixError(errno, "Opening the serial port"));
  if (ioctl(fd.Get(), TIOCEXCL) != 0) return BackendResult::Failure(PosixError(errno, "Claiming the serial port"));
  auto current = EnumerateSystemSerial();
  if (!current.Succeeded()) return BackendResult::Failure(current.Error());
  if (std::ranges::none_of(current.Value(), [&](const auto& item) { return item.key == entry.key; })) {
    return BackendResult::Failure(TerminalError(Code::Disconnected));
  }
  return BackendResult::Success(std::make_unique<PosixSerial>(std::move(fd)));
}

} // namespace deviceio::detail

#endif
