#include "device_io_internal.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <thread>
#include <utility>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if !defined(__ANDROID__) && (defined(_WIN32) || defined(__linux__) || \
    (defined(__APPLE__) && TARGET_OS_OSX))
#define DEVICEIO_SYSTEM_SERIAL 1
#endif

namespace huxerui::deviceio::detail {

using Code = DeviceErrorCode;
using Entries = std::vector<DeviceEntry>;

DeviceError Error(Code code, std::string message) { return {code, std::move(message)}; }

DeviceError TerminalError(Code code) {
  switch (code) {
    case Code::Closed: return Error(code, "The connection is closed");
    case Code::Disconnected: return Error(code, "The device was disconnected");
    case Code::Busy: return Error(code, "The device or operation slot is busy");
    case Code::Timeout: return Error(code, "The transfer reached its deadline");
    default: return Error(code, "The device operation failed");
  }
}

std::optional<DeviceError> ValidateOptions(const IoOptions& options) {
  if (options.timeout && *options.timeout <= std::chrono::milliseconds::zero()) {
    return Error(Code::InvalidArgument, "The timeout must be positive");
  }
  return {};
}

std::optional<DeviceError> ValidateSettings(const SerialSettings& settings) {
  if (settings.baud_rate == 0 || settings.data_bits < 5 || settings.data_bits > 8 ||
      (settings.parity != Parity::None && settings.parity != Parity::Odd && settings.parity != Parity::Even) ||
      (settings.stop_bits != StopBits::One && settings.stop_bits != StopBits::Two)) {
    return Error(Code::InvalidArgument, "Invalid serial line settings");
  }
  return {};
}

Deadline MakeDeadline(const IoOptions& options, Clock::time_point admitted) {
  if (!options.timeout) return {};
  if (*options.timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - admitted)) {
    return Clock::time_point::max();
  }
  return admitted + *options.timeout;
}

bool Expired(Deadline deadline) { return deadline && Clock::now() >= *deadline; }

int PollMilliseconds(Deadline deadline, int ceiling) {
  if (!deadline) return ceiling;
  const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(*deadline - Clock::now()).count();
  return static_cast<int>(std::clamp<decltype(remaining)>(remaining, 0, ceiling));
}

namespace {

constexpr int exclusive_slot = 256;

DeviceError Unsupported() { return Error(Code::Unsupported, "The platform does not support this operation"); }

template <class T> T Failure(DeviceError error) {
  if constexpr (std::is_same_v<T, ReadResult>) {
    return { {}, std::move(error) };
  } else if constexpr (std::is_same_v<T, WriteResult>) {
    return { 0, true, std::move(error) };
  } else {
    return T::Failure(std::move(error));
  }
}

template <class T> std::optional<Code> FailureCode(const T& result) {
  if constexpr (std::is_same_v<T, ReadResult> || std::is_same_v<T, WriteResult>) {
    return result.error ? std::optional(result.error->code) : std::nullopt;
  } else {
    return result.Succeeded() ? std::nullopt : std::optional(result.Error().code);
  }
}

template <class T> void ApplyTerminal(T& result, Code code) {
  if constexpr (std::is_same_v<T, ReadResult> || std::is_same_v<T, WriteResult>) {
    result.error = TerminalError(code);
  } else {
    result = T::Failure(TerminalError(code));
  }
}

class Session;

struct Lease {
  std::weak_ptr<Session> session;
  bool removed = false;
};

class Session : public std::enable_shared_from_this<Session> {
public:
  explicit Session(std::shared_ptr<Lease> lease) : lease_(std::move(lease)) {}
  virtual ~Session() = default;

  template <class T, class Function>
  static Task<T> Run(std::shared_ptr<Session> session, int slot, Function function) {
    return AwaitCallback<T>(
        [session = std::move(session), slot, function = std::move(function)](CallbackCompletion<T> complete)
            -> std::function<void()> {
          if (!session) {
            complete.Complete(Failure<T>(TerminalError(Code::Closed)));
            return {};
          }

          auto stop = std::make_shared<std::stop_source>();
          {
            std::lock_guard lock(session->mutex_);
            if (session->terminal_) {
              complete.Complete(Failure<T>(TerminalError(*session->terminal_)));
              return {};
            }
            if (session->active_.contains(slot) || session->active_.contains(exclusive_slot) ||
                (slot == exclusive_slot && !session->active_.empty())) {
              complete.Complete(Failure<T>(TerminalError(Code::Busy)));
              return {};
            }
            session->active_.emplace(slot, stop);
          }

          const auto admitted = Clock::now();
          try {
            std::thread([session, slot, stop, complete, admitted, function = std::move(function)]() mutable {
              auto execute = [&]() -> T {
                try {
                  return function(stop->get_token(), admitted);
                } catch (const std::exception& error) {
                  return Failure<T>(Error(Code::Io, error.what()));
                } catch (...) {
                  return Failure<T>(Error(Code::Io, "Unexpected platform operation failure"));
                }
              };
              session->Finish(slot, execute(), complete);
            }).detach();
          } catch (const std::exception& error) {
            session->Finish(slot, Failure<T>(Error(Code::Io, error.what())), complete);
          }
          return [stop] { stop->request_stop(); };
        });
  }

  void End(Code reason = Code::Closed) noexcept {
    bool release;
    {
      std::lock_guard lock(mutex_);
      SetTerminal(reason);
      release = BeginRelease();
    }
    if (release) {
      try {
        std::thread([self = shared_from_this()] { self->Release(); }).detach();
      } catch (...) {
        Release();
      }
    }
  }

  static Task<void> Close(std::shared_ptr<Session> session) {
    return AwaitCallback<void>([session = std::move(session)](CallbackCompletion<void> complete)
                                   -> std::function<void()> {
      if (!session) {
        complete.Complete();
        return {};
      }
      session->End();
      std::lock_guard lock(session->mutex_);
      if (session->released_) {
        complete.Complete();
      } else {
        session->closing_.push_back(complete);
      }
      return {};
    });
  }

protected:
  virtual void ReleaseBackend() noexcept = 0;

private:
  void SetTerminal(Code reason) noexcept {
    if (terminal_) return;
    terminal_ = reason;
    for (const auto& [slot, stop] : active_) {
      stop->request_stop();
    }
  }

  bool BeginRelease() noexcept {
    if (!terminal_ || releasing_ || !active_.empty()) return false;
    releasing_ = true;
    return true;
  }

  template <class T> void Finish(int slot, T result, CallbackCompletion<T> complete) {
    bool release;
    {
      std::lock_guard lock(mutex_);
      active_.erase(slot);
      const auto failure_code = FailureCode(result);
      if (failure_code == Code::Disconnected) SetTerminal(Code::Disconnected);
      if (terminal_ && terminal_ != failure_code) ApplyTerminal(result, *terminal_);
      complete.Complete(std::move(result));
      release = BeginRelease();
    }
    if (release) Release();
  }

  void Release() noexcept {
    ReleaseBackend();
    lease_.reset();
    std::lock_guard lock(mutex_);
    released_ = true;
    for (const auto& complete : closing_) complete.Complete();
    closing_.clear();
  }

  std::shared_ptr<Lease> lease_;
  std::mutex mutex_;
  std::map<int, std::shared_ptr<std::stop_source>> active_;
  std::vector<CallbackCompletion<void>> closing_;
  std::optional<Code> terminal_;
  bool releasing_ = false;
  bool released_ = false;
};

} // namespace

class UsbSession final : public Session {
public:
  UsbSession(std::unique_ptr<UsbBackend> backend, std::shared_ptr<Lease> lease)
      : Session(std::move(lease)), interfaces(backend->Interfaces()), backend_(std::move(backend)) {}

  const std::vector<UsbInterfaceInfo> interfaces;

  DeviceResult<void> Claim(UsbInterfaceId id, std::stop_token stop) {
    if (stop.stop_requested()) return Failure<DeviceResult<void>>(TerminalError(Code::Closed));
    if (std::ranges::find(interfaces, id, &UsbInterfaceInfo::id) == interfaces.end()) {
      return Failure<DeviceResult<void>>(Error(Code::InvalidArgument, "The USB interface or alternate setting is absent"));
    }
    if (auto claimed = claims_[id.number]) {
      if (*claimed == id.alternate_setting) return DeviceResult<void>::Success();
      return Failure<DeviceResult<void>>(TerminalError(Code::Busy));
    }
    auto result = backend_->Claim(id);
    if (result.Succeeded()) claims_[id.number] = id.alternate_setting;
    return result;
  }

  DeviceResult<UsbEndpointInfo> Endpoint(UsbInterfaceId id, std::uint8_t address, bool input) const {
    if (claims_[id.number] != id.alternate_setting || ((address & 0x80) != 0) != input) {
      return Failure<DeviceResult<UsbEndpointInfo>>(Error(Code::InvalidArgument, "The endpoint direction or claim is invalid"));
    }
    const auto interface = std::ranges::find(interfaces, id, &UsbInterfaceInfo::id);
    const auto endpoint = std::ranges::find(interface->endpoints, address, &UsbEndpointInfo::address);
    if (endpoint == interface->endpoints.end()) {
      return Failure<DeviceResult<UsbEndpointInfo>>(Error(Code::InvalidArgument, "The USB endpoint is absent"));
    }
    if (endpoint->type != UsbTransferType::Bulk && endpoint->type != UsbTransferType::Interrupt) {
      return Failure<DeviceResult<UsbEndpointInfo>>(Unsupported());
    }
    return DeviceResult<UsbEndpointInfo>::Success(*endpoint);
  }

  std::optional<DeviceError> ValidateControl(UsbControlSetup setup, bool input) const {
    const auto invalid = Error(Code::InvalidArgument, "The USB control request direction, recipient, or request is invalid");
    if (((setup.request_type & 0x80) != 0) != input) return invalid;
    if (!input && (setup.request_type & 0x60) == 0 &&
        (setup.request == 9 || setup.request == 11)) return invalid;
    const auto recipient = setup.request_type & 0x1f;
    const auto index = static_cast<std::uint8_t>(setup.index);
    if (recipient == 1 && !claims_[index]) return invalid;
    if (recipient == 2) {
      const auto claimed = [&](const UsbInterfaceInfo& interface) {
        return claims_[interface.id.number] == interface.id.alternate_setting &&
               std::ranges::find(interface.endpoints, index, &UsbEndpointInfo::address) != interface.endpoints.end();
      };
      if (!std::ranges::any_of(interfaces, claimed)) return invalid;
    }
    return {};
  }

  UsbBackend& Backend() { return *backend_; }

private:
  void ReleaseBackend() noexcept override { backend_.reset(); }

  std::unique_ptr<UsbBackend> backend_;
  std::array<std::optional<std::uint8_t>, 256> claims_{};
};

class SerialSession final : public Session {
public:
  SerialSession(std::unique_ptr<SerialBackend> backend, std::shared_ptr<Lease> lease, SerialSettings settings)
      : Session(std::move(lease)), backend_(std::move(backend)), settings_(settings) {}

  DeviceResult<void> Configure(SerialSettings settings, std::stop_token stop) {
    if (stop.stop_requested()) return Failure<DeviceResult<void>>(TerminalError(Code::Closed));
    auto result = backend_->Configure(settings);
    if (result.Succeeded()) {
      settings_ = settings;
      return result;
    }
    auto& failure = result.Error();
    if (failure.code == Code::Unsupported || failure.code == Code::Disconnected) return result;

    const auto restored = backend_->Configure(settings_);
    if (restored.Succeeded()) return result;

    failure.code = restored.Error().code == Code::Disconnected ? Code::Disconnected : Code::Closed;
    End(failure.code);
    failure.message += ". Restoring the previous settings failed. " + restored.Error().message;
    return result;
  }

  SerialBackend& Backend() { return *backend_; }

private:
  void ReleaseBackend() noexcept override { backend_.reset(); }

  std::unique_ptr<SerialBackend> backend_;
  SerialSettings settings_;
};

Task<DeviceResult<Entries>> UsbProvider::EnumerateSerial() {
  co_return Failure<DeviceResult<Entries>>(Unsupported());
}

namespace {

using CatalogEntries = std::map<std::uint64_t, DeviceEntry>;
std::atomic_uint64_t next_device_id{1};

void Refresh(CatalogEntries& current, Entries entries) {
  CatalogEntries refreshed;
  for (auto& entry : entries) {
    const auto match = std::ranges::find_if(current, [&](const auto& item) {
      return item.second.key == entry.key;
    });
    const auto id = match == current.end() ? next_device_id.fetch_add(1) : match->first;
    refreshed.emplace(id, std::move(entry));
  }
  current = std::move(refreshed);
}

} // namespace

class Catalog final : public std::enable_shared_from_this<Catalog> {
public:
  void Shutdown() {
    closed_ = true;
    for (auto& [key, weak] : leases_) {
      if (auto lease = weak.lock()) {
        lease->removed = true;
        if (auto session = lease->session.lock()) session->End();
      }
    }
    usb_.reset();
  }

  Task<DeviceResult<std::vector<UsbDeviceInfo>>> EnumerateUsb() {
    auto refreshed = co_await RefreshUsb();
    if (!refreshed.Succeeded()) co_return Failure<DeviceResult<std::vector<UsbDeviceInfo>>>(refreshed.Error());
    std::vector<UsbDeviceInfo> result;
    for (const auto& [id, entry] : usb_entries_) {
      result.push_back({{id}, entry.vendor_id, entry.product_id, entry.name});
    }
    co_return DeviceResult<std::vector<UsbDeviceInfo>>::Success(std::move(result));
  }

  Task<DeviceResult<std::vector<SerialPortInfo>>> EnumerateSerial() {
    auto refreshed = co_await RefreshSerial();
    if (!refreshed.Succeeded()) co_return Failure<DeviceResult<std::vector<SerialPortInfo>>>(refreshed.Error());
    std::vector<SerialPortInfo> result;
    for (const auto& [id, entry] : serial_entries_) result.push_back({{id}, entry.name});
    co_return DeviceResult<std::vector<SerialPortInfo>>::Success(std::move(result));
  }

  Task<DeviceResult<void>> RequestAccess(UsbDeviceId id) {
    auto refreshed = co_await RefreshUsb();
    if (!refreshed.Succeeded()) co_return refreshed;
    auto item = usb_entries_.find(id.token);
    if (item == usb_entries_.end()) co_return Failure<DeviceResult<void>>(TerminalError(Code::Disconnected));
    auto provider = usb_;
    auto result = co_await provider->RequestAccess(item->second);
    if (!usb_entries_.contains(id.token)) co_return Failure<DeviceResult<void>>(TerminalError(Code::Disconnected));
    co_return result;
  }

  Task<DeviceResult<UsbConnection>> OpenUsb(UsbDeviceId id) {
    auto refreshed = co_await RefreshUsb();
    if (!refreshed.Succeeded()) co_return Failure<DeviceResult<UsbConnection>>(refreshed.Error());
    auto item = usb_entries_.find(id.token);
    if (item == usb_entries_.end()) co_return Failure<DeviceResult<UsbConnection>>(TerminalError(Code::Disconnected));
    const auto entry = item->second;
    auto lease = Acquire(entry.attachment_key);
    if (!lease) co_return Failure<DeviceResult<UsbConnection>>(TerminalError(Code::Busy));
    auto provider = usb_;
    auto opened = co_await provider->Open(entry, lease);
    if (lease->removed) co_return Failure<DeviceResult<UsbConnection>>(TerminalError(Code::Disconnected));
    if (!opened.Succeeded()) co_return Failure<DeviceResult<UsbConnection>>(opened.Error());
    auto session = std::make_shared<UsbSession>(std::move(opened).Value(), lease);
    lease->session = session;
    co_return DeviceResult<UsbConnection>::Success(UsbConnection(std::move(session)));
  }

  Task<DeviceResult<SerialConnection>> OpenSerial(SerialPortId id, SerialSettings settings) {
    if (auto invalid = ValidateSettings(settings)) co_return Failure<DeviceResult<SerialConnection>>(std::move(*invalid));
    auto refreshed = co_await RefreshSerial();
    if (!refreshed.Succeeded()) co_return Failure<DeviceResult<SerialConnection>>(refreshed.Error());
    auto item = serial_entries_.find(id.token);
    if (item == serial_entries_.end()) co_return Failure<DeviceResult<SerialConnection>>(TerminalError(Code::Disconnected));
    const auto entry = item->second;
    auto lease = Acquire(entry.attachment_key);
    if (!lease) co_return Failure<DeviceResult<SerialConnection>>(TerminalError(Code::Busy));
#if defined(__ANDROID__)
    auto provider = usb_;
    auto approved = co_await provider->RequestAccess(entry);
    if (!approved.Succeeded()) co_return Failure<DeviceResult<SerialConnection>>(approved.Error());
    if (lease->removed) co_return Failure<DeviceResult<SerialConnection>>(TerminalError(Code::Disconnected));
    auto usb = co_await provider->Open(entry, lease);
    if (!usb.Succeeded()) co_return Failure<DeviceResult<SerialConnection>>(usb.Error());
    auto bind = [control = *entry.cdc_interface, transport = std::move(usb).Value()]() mutable {
      return OpenCdc(std::move(transport), control);
    };
#else
    auto bind = [entry] { return OpenSystemSerial(entry); };
#endif
    struct ConfiguredPort {
      std::shared_ptr<Lease> reservation;
      std::unique_ptr<SerialBackend> backend;
    };
    auto configured = co_await RunWorker([bind = std::move(bind), settings, lease]() mutable
                                            -> DeviceResult<ConfiguredPort> {
      auto opened = bind();
      if (!opened.Succeeded()) return DeviceResult<ConfiguredPort>::Failure(opened.Error());
      auto result = opened.Value()->Configure(settings);
      if (!result.Succeeded()) return DeviceResult<ConfiguredPort>::Failure(result.Error());
      return DeviceResult<ConfiguredPort>::Success({lease, std::move(opened).Value()});
    });
    if (lease->removed) co_return Failure<DeviceResult<SerialConnection>>(TerminalError(Code::Disconnected));
    if (!configured.Succeeded()) co_return Failure<DeviceResult<SerialConnection>>(configured.Error());
    auto session = std::make_shared<SerialSession>(std::move(configured).Value().backend, lease, settings);
    lease->session = session;
    co_return DeviceResult<SerialConnection>::Success(SerialConnection(std::move(session)));
  }

private:
  std::shared_ptr<Lease> Acquire(const std::string& key) {
    std::erase_if(leases_, [](const auto& item) { return item.second.expired(); });
    if (closed_ || leases_.contains(key)) return {};
    auto lease = std::make_shared<Lease>();
    leases_.emplace(key, lease);
    return lease;
  }

  std::shared_ptr<UsbProvider> Usb() {
    if (closed_) return {};
    if (!usb_) {
#if defined(__ANDROID__)
      usb_ = OpenPlatformModule<std::shared_ptr<UsbProvider>>(usb_provider_type);
#elif defined(DEVICEIO_USB_BACKEND)
      usb_ = MakeDesktopUsbProvider();
#endif
      if (usb_) {
        usb_->ObserveRemoval([weak = weak_from_this()](const std::string& key) {
          if (auto self = weak.lock()) self->Retire(key);
        });
      }
    }
    return usb_;
  }

  void Retire(const std::string& key) {
    std::erase_if(usb_entries_, [&](const auto& item) { return item.second.attachment_key == key; });
    std::erase_if(serial_entries_, [&](const auto& item) { return item.second.attachment_key == key; });
    if (auto item = leases_.find(key); item != leases_.end()) {
      if (auto lease = item->second.lock()) {
        lease->removed = true;
        if (auto session = lease->session.lock()) session->End(Code::Disconnected);
      }
    }
  }

  void Update(CatalogEntries& current, Entries entries) {
    std::vector<std::string> removed;
    for (const auto& [id, entry] : current) {
      const bool present = std::ranges::any_of(entries, [&](const DeviceEntry& item) {
        return item.attachment_key == entry.attachment_key;
      });
      if (!present) removed.push_back(entry.attachment_key);
    }
    for (const auto& key : removed) Retire(key);
    Refresh(current, std::move(entries));
  }

  Task<DeviceResult<void>> RefreshUsb() {
    auto provider = Usb();
    if (!provider) co_return Failure<DeviceResult<void>>(closed_ ? TerminalError(Code::Closed) : Unsupported());
    auto entries = co_await provider->Enumerate();
    if (closed_) co_return Failure<DeviceResult<void>>(TerminalError(Code::Closed));
    if (!entries.Succeeded()) co_return Failure<DeviceResult<void>>(entries.Error());
    Update(usb_entries_, std::move(entries).Value());
    co_return DeviceResult<void>::Success();
  }

  Task<DeviceResult<void>> RefreshSerial() {
    if (closed_) co_return Failure<DeviceResult<void>>(TerminalError(Code::Closed));
#if defined(__ANDROID__)
    auto provider = Usb();
    auto entries = co_await provider->EnumerateSerial();
#elif defined(DEVICEIO_SYSTEM_SERIAL)
    auto entries = co_await serial_discovery_.Run([](std::stop_token) { return EnumerateSystemSerial(); });
#else
    auto entries = Failure<DeviceResult<Entries>>(Unsupported());
#endif
    if (closed_) co_return Failure<DeviceResult<void>>(TerminalError(Code::Closed));
    if (!entries.Succeeded()) co_return Failure<DeviceResult<void>>(entries.Error());
    Update(serial_entries_, std::move(entries).Value());
    co_return DeviceResult<void>::Success();
  }

  WorkerSequence serial_discovery_;
  CatalogEntries usb_entries_;
  CatalogEntries serial_entries_;
  std::map<std::string, std::weak_ptr<Lease>> leases_;
  std::shared_ptr<UsbProvider> usb_;
  bool closed_ = false;
};

namespace {

struct RuntimeOwner {
  std::shared_ptr<Catalog> catalog = std::make_shared<Catalog>();
  ~RuntimeOwner() { catalog->Shutdown(); }
};

template <class R, class... Args>
Task<R> WithCatalog(std::weak_ptr<Catalog> catalog, Task<R> (Catalog::*operation)(Args...), Args... parameters) {
  auto current = catalog.lock();
  if (!current) co_return R::Failure(TerminalError(Code::Closed));
  co_return co_await std::invoke(operation, *current, std::move(parameters)...);
}

} // namespace

#if !defined(DEVICEIO_SYSTEM_SERIAL)
DeviceResult<std::unique_ptr<SerialBackend>> OpenSystemSerial(const DeviceEntry&) {
  return Failure<DeviceResult<std::unique_ptr<SerialBackend>>>(Unsupported());
}
#endif

} // namespace deviceio::detail

namespace huxerui::deviceio {

using detail::Code;

UsbConnection::UsbConnection(std::shared_ptr<detail::UsbSession> session) : session_(std::move(session)) {}
UsbConnection::UsbConnection(UsbConnection&&) noexcept = default;
UsbConnection& UsbConnection::operator=(UsbConnection&& other) noexcept {
  if (this != &other) {
    if (session_) session_->End();
    session_ = std::move(other.session_);
  }
  return *this;
}
UsbConnection::~UsbConnection() { if (session_) session_->End(); }

std::vector<UsbInterfaceInfo> UsbConnection::Interfaces() const {
  return session_ ? session_->interfaces : std::vector<UsbInterfaceInfo>{};
}

Task<DeviceResult<void>> UsbConnection::ClaimInterfaceAsync(UsbInterfaceId id) const {
  return detail::Session::Run<DeviceResult<void>>(session_, detail::exclusive_slot,
      [session = session_, id](std::stop_token stop, detail::Clock::time_point) { return session->Claim(id, stop); });
}

Task<ReadResult> UsbConnection::ReadAsync(
    UsbInterfaceId id, std::uint8_t address, std::size_t max_bytes, IoOptions options) const {
  return detail::Session::Run<ReadResult>(session_, address,
      [session = session_, id, address, max_bytes, options]
      (std::stop_token stop, detail::Clock::time_point admitted) {
        if (auto invalid = detail::ValidateOptions(options)) return detail::Failure<ReadResult>(std::move(*invalid));
        if (max_bytes == 0) return detail::Failure<ReadResult>(detail::Error(Code::InvalidArgument, "Read size must be positive"));
        auto endpoint = session->Endpoint(id, address, true);
        if (!endpoint.Succeeded()) return detail::Failure<ReadResult>(endpoint.Error());
        return session->Backend().Read(endpoint.Value(), max_bytes, detail::MakeDeadline(options, admitted), stop);
      });
}

Task<WriteResult> UsbConnection::WriteAsync(
    UsbInterfaceId id, std::uint8_t address, Bytes bytes, IoOptions options) const {
  return detail::Session::Run<WriteResult>(session_, address,
      [session = session_, id, address, options, bytes = std::move(bytes)](std::stop_token stop, detail::Clock::time_point admitted) {
        if (auto invalid = detail::ValidateOptions(options)) return detail::Failure<WriteResult>(std::move(*invalid));
        auto endpoint = session->Endpoint(id, address, false);
        if (!endpoint.Succeeded()) return detail::Failure<WriteResult>(endpoint.Error());
        return session->Backend().Write(endpoint.Value(), bytes, detail::MakeDeadline(options, admitted), stop);
      });
}

Task<ReadResult> UsbConnection::ControlInAsync(UsbControlSetup setup, std::uint16_t length, IoOptions options) const {
  return detail::Session::Run<ReadResult>(session_, 0,
      [session = session_, setup, length, options](std::stop_token stop, detail::Clock::time_point admitted) {
        if (auto invalid = detail::ValidateOptions(options)) return detail::Failure<ReadResult>(std::move(*invalid));
        if (auto invalid = session->ValidateControl(setup, true)) return detail::Failure<ReadResult>(std::move(*invalid));
        return session->Backend().ControlIn(setup, length, detail::MakeDeadline(options, admitted), stop);
      });
}

Task<WriteResult> UsbConnection::ControlOutAsync(UsbControlSetup setup, Bytes bytes, IoOptions options) const {
  return detail::Session::Run<WriteResult>(session_, 0,
      [session = session_, setup, options, bytes = std::move(bytes)](std::stop_token stop, detail::Clock::time_point admitted) {
        if (auto invalid = detail::ValidateOptions(options)) return detail::Failure<WriteResult>(std::move(*invalid));
        if (auto invalid = session->ValidateControl(setup, false)) return detail::Failure<WriteResult>(std::move(*invalid));
        if (bytes.size() > std::numeric_limits<std::uint16_t>::max()) {
          return detail::Failure<WriteResult>(detail::Error(Code::InvalidArgument, "The control data stage exceeds wLength"));
        }
        return session->Backend().ControlOut(setup, bytes, detail::MakeDeadline(options, admitted), stop);
      });
}

Task<void> UsbConnection::CloseAsync() const { return detail::Session::Close(session_); }

UsbHost::UsbHost(const std::shared_ptr<detail::Catalog>& catalog) : catalog_(catalog) {}

Task<DeviceResult<std::vector<UsbDeviceInfo>>> UsbHost::EnumerateAsync() const {
  return detail::WithCatalog(catalog_, &detail::Catalog::EnumerateUsb);
}

Task<DeviceResult<void>> UsbHost::RequestAccessAsync(UsbDeviceId id) const {
  return detail::WithCatalog(catalog_, &detail::Catalog::RequestAccess, id);
}

Task<DeviceResult<UsbConnection>> UsbHost::OpenAsync(UsbDeviceId id) const {
  return detail::WithCatalog(catalog_, &detail::Catalog::OpenUsb, id);
}

SerialConnection::SerialConnection(std::shared_ptr<detail::SerialSession> session) : session_(std::move(session)) {}
SerialConnection::SerialConnection(SerialConnection&&) noexcept = default;
SerialConnection& SerialConnection::operator=(SerialConnection&& other) noexcept {
  if (this != &other) {
    if (session_) session_->End();
    session_ = std::move(other.session_);
  }
  return *this;
}
SerialConnection::~SerialConnection() { if (session_) session_->End(); }

Task<DeviceResult<void>> SerialConnection::ConfigureAsync(SerialSettings settings) const {
  return detail::Session::Run<DeviceResult<void>>(session_, detail::exclusive_slot,
      [session = session_, settings](std::stop_token stop, detail::Clock::time_point) {
        if (auto invalid = detail::ValidateSettings(settings)) {
          return detail::Failure<DeviceResult<void>>(std::move(*invalid));
        }
        return session->Configure(settings, stop);
      });
}

Task<ReadResult> SerialConnection::ReadAsync(std::size_t max_bytes, IoOptions options) const {
  return detail::Session::Run<ReadResult>(session_, 1,
      [session = session_, max_bytes, options](std::stop_token stop, detail::Clock::time_point admitted) {
        if (auto invalid = detail::ValidateOptions(options)) return detail::Failure<ReadResult>(std::move(*invalid));
        if (max_bytes == 0) return detail::Failure<ReadResult>(detail::Error(Code::InvalidArgument, "Read size must be positive"));
        return session->Backend().Read(max_bytes, detail::MakeDeadline(options, admitted), stop);
      });
}

Task<WriteResult> SerialConnection::WriteAsync(Bytes bytes, IoOptions options) const {
  return detail::Session::Run<WriteResult>(session_, 2,
      [session = session_, options, bytes = std::move(bytes)](std::stop_token stop, detail::Clock::time_point admitted) {
        if (auto invalid = detail::ValidateOptions(options)) return detail::Failure<WriteResult>(std::move(*invalid));
        if (bytes.empty()) return WriteResult{};
        return session->Backend().Write(bytes, detail::MakeDeadline(options, admitted), stop);
      });
}

Task<void> SerialConnection::CloseAsync() const { return detail::Session::Close(session_); }

Serial::Serial(const std::shared_ptr<detail::Catalog>& catalog) : catalog_(catalog) {}

Task<DeviceResult<std::vector<SerialPortInfo>>> Serial::EnumerateAsync() const {
  return detail::WithCatalog(catalog_, &detail::Catalog::EnumerateSerial);
}

Task<DeviceResult<SerialConnection>> Serial::OpenAsync(SerialPortId id, SerialSettings settings) const {
  return detail::WithCatalog(catalog_, &detail::Catalog::OpenSerial, id, settings);
}

void Install(ApplicationContext& context) {
  auto owner = std::make_shared<detail::RuntimeOwner>();
  context.Provide(std::shared_ptr<UsbHost>(new UsbHost(owner->catalog)));
  context.Provide(std::shared_ptr<Serial>(new Serial(owner->catalog)));
#if defined(__ANDROID__)
  detail::RegisterUsbFactory(context);
#endif
  context.Provide(std::move(owner));
}

} // namespace deviceio
