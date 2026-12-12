#include "device_io_internal.h"

#ifdef DEVICEIO_USB_BACKEND

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <libusb.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <thread>
#include <utility>

namespace huxerui::deviceio::detail {

using Code = DeviceErrorCode;

struct UsbPlatform final {
  explicit UsbPlatform(bool discover) {
    const libusb_init_option option{LIBUSB_OPTION_NO_DEVICE_DISCOVERY, {}};
    status = libusb_init_context(&context, discover ? nullptr : &option, discover ? 0 : 1);
  }

  ~UsbPlatform() {
    if (context) libusb_exit(context);
  }

  libusb_context* context = nullptr;
  int status = LIBUSB_ERROR_OTHER;
};

std::shared_ptr<UsbPlatform> MakeUsbPlatform(bool system_discovery) {
  return std::make_shared<UsbPlatform>(system_discovery);
}

namespace {

using Entries = std::vector<DeviceEntry>;

DeviceError UsbError(int status) {
  const auto code = [&] {
    switch (status) {
      case LIBUSB_ERROR_ACCESS: return Code::PermissionDenied;
      case LIBUSB_ERROR_NO_DEVICE: return Code::Disconnected;
      case LIBUSB_ERROR_BUSY: return Code::Busy;
      case LIBUSB_ERROR_TIMEOUT: return Code::Timeout;
      case LIBUSB_ERROR_INVALID_PARAM: return Code::InvalidArgument;
      case LIBUSB_ERROR_NOT_SUPPORTED:
      case LIBUSB_ERROR_NOT_FOUND: return Code::Unsupported;
      default: return Code::Io;
    }
  }();
  return Error(code, libusb_strerror(status));
}

struct TransferResult {
  std::size_t count = 0;
  bool exact = true;
  std::optional<DeviceError> error;
};

struct TransferCompletion {
  std::atomic<bool> finished = false;
  libusb_transfer_status status = LIBUSB_TRANSFER_ERROR;
  int length = 0;

  static void LIBUSB_CALL Complete(libusb_transfer* transfer) {
    auto& result = *static_cast<TransferCompletion*>(transfer->user_data);
    result.status = transfer->status;
    result.length = transfer->actual_length;
    result.finished.store(true, std::memory_order_release);
  }
};

using Transfer = std::unique_ptr<libusb_transfer, decltype(&libusb_free_transfer)>;

TransferResult Wait(UsbPlatform& platform, libusb_transfer& transfer, TransferCompletion& result,
                    Deadline deadline, std::stop_token stop) {
  if (stop.stop_requested()) return {0, true, TerminalError(Code::Closed)};
  if (Expired(deadline)) return {0, true, TerminalError(Code::Timeout)};
  if (const int status = libusb_submit_transfer(&transfer); status < 0) return {0, true, UsbError(status)};
  std::optional<Code> cancel_reason;
  while (!result.finished.load(std::memory_order_acquire)) {
    if (!cancel_reason && (stop.stop_requested() || Expired(deadline))) {
      cancel_reason = stop.stop_requested() ? Code::Closed : Code::Timeout;
      libusb_cancel_transfer(&transfer);
    }
    const int delay = cancel_reason ? 25 : PollMilliseconds(deadline, 25);
    timeval wait{0, delay * 1000};
    const int status = libusb_handle_events_timeout(platform.context, &wait);
    if (status < 0 && status != LIBUSB_ERROR_INTERRUPTED) {
      if (!cancel_reason) {
        cancel_reason = Code::Io;
        libusb_cancel_transfer(&transfer);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  const auto count = static_cast<std::size_t>(std::max(0, result.length));
  if (result.status == LIBUSB_TRANSFER_NO_DEVICE) return {count, false, TerminalError(Code::Disconnected)};
  if (result.status == LIBUSB_TRANSFER_COMPLETED) {
    return {count, true, cancel_reason ? std::optional(TerminalError(*cancel_reason)) : std::nullopt};
  }
  if (cancel_reason) return {count, false, TerminalError(*cancel_reason)};
  if (result.status == LIBUSB_TRANSFER_TIMED_OUT) return {count, false, TerminalError(Code::Timeout)};
  if (result.status == LIBUSB_TRANSFER_STALL) return {count, false, Error(Code::Io, "The USB endpoint stalled")};
  if (result.status == LIBUSB_TRANSFER_OVERFLOW) return {0, false, Error(Code::Io, "The USB transfer overflowed")};
  return {count, false, Error(Code::Io, "The USB transfer failed")};
}

UsbTransferType Type(std::uint8_t attributes) {
  switch (attributes & LIBUSB_TRANSFER_TYPE_MASK) {
    case LIBUSB_TRANSFER_TYPE_BULK: return UsbTransferType::Bulk;
    case LIBUSB_TRANSFER_TYPE_INTERRUPT: return UsbTransferType::Interrupt;
    case LIBUSB_TRANSFER_TYPE_ISOCHRONOUS: return UsbTransferType::Isochronous;
    default: return UsbTransferType::Control;
  }
}

std::vector<UsbInterfaceInfo> Describe(const libusb_config_descriptor& config) {
  std::vector<UsbInterfaceInfo> interfaces;
  for (int i = 0; i < config.bNumInterfaces; ++i) {
    const auto& group = config.interface[i];
    for (int j = 0; j < group.num_altsetting; ++j) {
      const auto& item = group.altsetting[j];
      auto& interface = interfaces.emplace_back(UsbInterfaceInfo{
          {item.bInterfaceNumber, item.bAlternateSetting}, item.bInterfaceClass,
          item.bInterfaceSubClass, item.bInterfaceProtocol, {}});
      for (int k = 0; k < item.bNumEndpoints; ++k) {
        const auto& endpoint = item.endpoint[k];
        interface.endpoints.push_back({endpoint.bEndpointAddress, Type(endpoint.bmAttributes),
                                      static_cast<std::uint16_t>(endpoint.wMaxPacketSize & 0x7ff)});
      }
    }
  }
  return interfaces;
}

using Handle = std::unique_ptr<libusb_device_handle, decltype(&libusb_close)>;
using Config = std::unique_ptr<libusb_config_descriptor, decltype(&libusb_free_config_descriptor)>;

class Transport final : public UsbBackend {
public:
  Transport(std::shared_ptr<UsbPlatform> platform, std::shared_ptr<void> descriptor_owner,
            std::shared_ptr<void> reservation, Handle handle, Config config)
      : platform_(std::move(platform)), reservation_(std::move(reservation)),
        descriptor_owner_(std::move(descriptor_owner)), handle_(std::move(handle)), config_(std::move(config)),
        interfaces_(Describe(*config_)) {}

  ~Transport() override {
    for (auto number : claimed_) libusb_release_interface(handle_.get(), number);
    handle_.reset();
    descriptor_owner_.reset();
  }

  std::vector<UsbInterfaceInfo> Interfaces() const override { return interfaces_; }

  DeviceResult<void> Claim(UsbInterfaceId interface) override {
    const int status = libusb_claim_interface(handle_.get(), interface.number);
    if (status < 0) return DeviceResult<void>::Failure(UsbError(status));
    if (interface.alternate_setting != 0 || std::ranges::any_of(interfaces_, [&](const auto& item) {
          return item.id.number == interface.number && item.id.alternate_setting != 0;
        })) {
      const int alternate = libusb_set_interface_alt_setting(handle_.get(), interface.number, interface.alternate_setting);
      if (alternate < 0) {
        libusb_release_interface(handle_.get(), interface.number);
        return DeviceResult<void>::Failure(UsbError(alternate));
      }
    }
    claimed_.push_back(interface.number);
    return DeviceResult<void>::Success();
  }

  ReadResult Read(UsbEndpointInfo endpoint, std::size_t limit, Deadline deadline, std::stop_token stop) override {
    if (limit > INT_MAX) return {{}, Error(Code::InvalidArgument, "USB read size exceeds the transfer limit")};
    Bytes bytes(limit);
    auto result = EndpointTransfer(endpoint, bytes, deadline, stop);
    bytes.resize(std::min(bytes.size(), result.count));
    return {std::move(bytes), std::move(result.error)};
  }

  WriteResult Write(UsbEndpointInfo endpoint, std::span<const std::byte> bytes, Deadline deadline, std::stop_token stop) override {
    if (bytes.size() > INT_MAX) return {0, true, Error(Code::InvalidArgument, "USB write size exceeds the transfer limit")};
    auto result = EndpointTransfer(endpoint, bytes, deadline, stop);
    return {result.count, result.exact, std::move(result.error)};
  }

  ReadResult ControlIn(UsbControlSetup setup, std::uint16_t length, Deadline deadline, std::stop_token stop) override {
    Bytes buffer(LIBUSB_CONTROL_SETUP_SIZE + length);
    auto result = Control(setup, buffer, deadline, stop);
    const auto count = std::min<std::size_t>(length, result.count);
    std::move(buffer.begin() + LIBUSB_CONTROL_SETUP_SIZE,
              buffer.begin() + LIBUSB_CONTROL_SETUP_SIZE + count, buffer.begin());
    buffer.resize(count);
    return {std::move(buffer), std::move(result.error)};
  }

  WriteResult ControlOut(UsbControlSetup setup, const Bytes& bytes, Deadline deadline, std::stop_token stop) override {
    Bytes buffer(LIBUSB_CONTROL_SETUP_SIZE + bytes.size());
    std::ranges::copy(bytes, buffer.begin() + LIBUSB_CONTROL_SETUP_SIZE);
    auto result = Control(setup, buffer, deadline, stop);
    return {result.count, result.exact, std::move(result.error)};
  }

  DeviceResult<std::pair<UsbInterfaceId, UsbInterfaceId>> CdcInterfaces(std::uint8_t control_number) const override {
    using Pair = std::pair<UsbInterfaceId, UsbInterfaceId>;
    const auto unsupported = [] {
      return DeviceResult<Pair>::Failure(Error(Code::Unsupported, "The device has no unambiguous CDC ACM interface pair"));
    };
    std::optional<UsbInterfaceId> control;
    std::optional<std::uint8_t> data_number;
    std::optional<std::uint8_t> call_management_data;
    bool invalid_union = false;
    for (int i = 0; i < config_->bNumInterfaces; ++i) {
      const auto& group = config_->interface[i];
      for (int j = 0; j < group.num_altsetting; ++j) {
        const auto& descriptor = group.altsetting[j];
        if (descriptor.bInterfaceNumber != control_number || descriptor.bAlternateSetting != 0 ||
            descriptor.bInterfaceClass != LIBUSB_CLASS_COMM || descriptor.bInterfaceSubClass != 2) continue;
        control = UsbInterfaceId{control_number, descriptor.bAlternateSetting};
        for (int offset = 0; offset + 2 <= descriptor.extra_length;) {
          const auto* extra = descriptor.extra + offset;
          const int length = extra[0];
          if (length < 2 || offset + length > descriptor.extra_length) break;
          if (length >= 3 && extra[1] == 0x24) {
            if (extra[2] == 0x06) {
              if (length == 5 && extra[3] == control_number &&
                  (!data_number || *data_number == extra[4])) {
                data_number = extra[4];
              } else {
                invalid_union = true;
              }
            } else if (extra[2] == 0x01 && length == 5 && (extra[3] & 0x02) != 0) {
              call_management_data = extra[4];
            }
          }
          offset += length;
        }
      }
    }
    if (!control || invalid_union) return unsupported();

    if (!data_number) {
      libusb_interface_association_descriptor_array* raw = nullptr;
      if (libusb_get_active_interface_association_descriptors(libusb_get_device(handle_.get()), &raw) == 0) {
        std::unique_ptr<libusb_interface_association_descriptor_array,
                        decltype(&libusb_free_interface_association_descriptors)>
            associations(raw, libusb_free_interface_association_descriptors);
        for (int i = 0; i < associations->length; ++i) {
          const auto& group = associations->iad[i];
          if (group.bFirstInterface == control_number && group.bInterfaceCount == 2 &&
              group.bFunctionClass == LIBUSB_CLASS_COMM && group.bFunctionSubClass == 2) {
            data_number = static_cast<std::uint8_t>(control_number + 1);
            break;
          }
        }
      }
    }
    if (!data_number) data_number = call_management_data;
    if (!data_number || *data_number == control_number) return unsupported();

    for (const auto& interface : interfaces_) {
      if (interface.id.number != *data_number || interface.class_code != LIBUSB_CLASS_DATA) continue;
      const auto bulk = [&](bool input) {
        return std::ranges::count_if(interface.endpoints, [&](const auto& endpoint) {
          return endpoint.type == UsbTransferType::Bulk && endpoint.max_packet_size > 0 &&
                 ((endpoint.address & 0x80) != 0) == input;
        });
      };
      if (bulk(true) == 1 && bulk(false) == 1) return DeviceResult<Pair>::Success({*control, interface.id});
    }
    return unsupported();
  }

private:
  TransferResult EndpointTransfer(UsbEndpointInfo endpoint, std::span<const std::byte> bytes, Deadline deadline, std::stop_token stop) {
    Transfer transfer(libusb_alloc_transfer(0), libusb_free_transfer);
    if (!transfer) return {0, true, Error(Code::Io, "Cannot allocate a USB transfer")};
    TransferCompletion completion;
    auto* data = reinterpret_cast<unsigned char*>(const_cast<std::byte*>(bytes.data()));
    const auto length = static_cast<int>(bytes.size());
    if (endpoint.type == UsbTransferType::Interrupt) {
      libusb_fill_interrupt_transfer(transfer.get(), handle_.get(), endpoint.address, data, length,
                                     TransferCompletion::Complete, &completion, 0);
    } else {
      libusb_fill_bulk_transfer(transfer.get(), handle_.get(), endpoint.address, data, length,
                                TransferCompletion::Complete, &completion, 0);
    }
    return Wait(*platform_, *transfer, completion, deadline, stop);
  }

  TransferResult Control(UsbControlSetup setup, Bytes& buffer, Deadline deadline, std::stop_token stop) {
    Transfer transfer(libusb_alloc_transfer(0), libusb_free_transfer);
    if (!transfer) return {0, true, Error(Code::Io, "Cannot allocate a USB control transfer")};
    TransferCompletion completion;
    auto* data = reinterpret_cast<unsigned char*>(buffer.data());
    libusb_fill_control_setup(data, setup.request_type, setup.request, setup.value, setup.index,
                              static_cast<std::uint16_t>(buffer.size() - LIBUSB_CONTROL_SETUP_SIZE));
    libusb_fill_control_transfer(transfer.get(), handle_.get(), data, TransferCompletion::Complete, &completion, 0);
    return Wait(*platform_, *transfer, completion, deadline, stop);
  }

  std::shared_ptr<UsbPlatform> platform_;
  std::shared_ptr<void> reservation_;
  std::shared_ptr<void> descriptor_owner_;
  Handle handle_;
  Config config_;
  std::vector<UsbInterfaceInfo> interfaces_;
  std::vector<std::uint8_t> claimed_;
};

DeviceResult<std::unique_ptr<UsbBackend>> Adopt(
    std::shared_ptr<UsbPlatform> platform, std::shared_ptr<void> descriptor_owner,
    std::shared_ptr<void> reservation, Handle handle) {
  libusb_config_descriptor* raw = nullptr;
  const int status = libusb_get_active_config_descriptor(libusb_get_device(handle.get()), &raw);
  if (status < 0) {
    handle.reset();
    return DeviceResult<std::unique_ptr<UsbBackend>>::Failure(UsbError(status));
  }
  Config config(raw, libusb_free_config_descriptor);
  return DeviceResult<std::unique_ptr<UsbBackend>>::Success(
      std::make_unique<Transport>(std::move(platform), std::move(descriptor_owner),
                                  std::move(reservation), std::move(handle), std::move(config)));
}

#if !defined(__ANDROID__)
struct UsbDeviceReference {
  UsbDeviceReference(std::shared_ptr<UsbPlatform> owner, libusb_device* device)
      : platform(std::move(owner)), value(libusb_ref_device(device), libusb_unref_device) {}
  std::shared_ptr<UsbPlatform> platform;
  std::unique_ptr<libusb_device, decltype(&libusb_unref_device)> value;
};

struct FreeDeviceList {
  void operator()(libusb_device** list) const { libusb_free_device_list(list, 1); }
};

class DesktopUsb final : public UsbProvider {
public:
  Task<DeviceResult<Entries>> Enumerate() override {
    return enumeration_sequence_.Run([](std::stop_token, std::shared_ptr<EnumerationContext> context)
                                        -> DeviceResult<Entries> {
      if (!context->platform) context->platform = MakeUsbPlatform(true);
      const auto& platform = context->platform;
      if (platform->status < 0) return DeviceResult<Entries>::Failure(UsbError(platform->status));
      libusb_device** raw = nullptr;
      const auto count = libusb_get_device_list(platform->context, &raw);
      if (count < 0) return DeviceResult<Entries>::Failure(UsbError(static_cast<int>(count)));
      std::unique_ptr<libusb_device*, FreeDeviceList> list(raw);
      Entries entries;
      for (decltype(libusb_get_device_list(nullptr, nullptr)) i = 0; i < count; ++i) {
        libusb_device_descriptor descriptor{};
        if (libusb_get_device_descriptor(raw[i], &descriptor) < 0 ||
            descriptor.bDeviceClass == LIBUSB_CLASS_HUB) continue;
        const auto key = "usb/" + std::to_string(reinterpret_cast<std::uintptr_t>(raw[i]));
        entries.push_back({key, {}, descriptor.idVendor, descriptor.idProduct, {}, key,
                           std::make_shared<UsbDeviceReference>(platform, raw[i])});
      }
      return DeviceResult<Entries>::Success(std::move(entries));
    }, enumeration_context_);
  }

  Task<DeviceResult<void>> RequestAccess(DeviceEntry) override {
    co_return DeviceResult<void>::Success();
  }

  Task<DeviceResult<std::unique_ptr<UsbBackend>>> Open(
      DeviceEntry entry, std::shared_ptr<void> reservation) override {
    return RunWorker([](DeviceEntry candidate, std::shared_ptr<void> held)
                         -> DeviceResult<std::unique_ptr<UsbBackend>> {
      auto device = std::static_pointer_cast<UsbDeviceReference>(candidate.platform);
      libusb_device_handle* raw = nullptr;
      const int status = libusb_open(device->value.get(), &raw);
      if (status < 0) return DeviceResult<std::unique_ptr<UsbBackend>>::Failure(UsbError(status));
      return Adopt(device->platform, {}, std::move(held), Handle(raw, libusb_close));
    }, std::move(entry), std::move(reservation));
  }

private:
  struct EnumerationContext { std::shared_ptr<UsbPlatform> platform; };
  WorkerSequence enumeration_sequence_;
  std::shared_ptr<EnumerationContext> enumeration_context_ = std::make_shared<EnumerationContext>();
};
#endif

} // namespace

#if defined(__ANDROID__)
DeviceResult<std::unique_ptr<UsbBackend>> WrapUsbDevice(
    std::shared_ptr<UsbPlatform> platform, int fd, std::shared_ptr<void> descriptor_owner,
    std::shared_ptr<void> reservation) {
  if (platform->status < 0) return DeviceResult<std::unique_ptr<UsbBackend>>::Failure(UsbError(platform->status));
  libusb_device_handle* raw = nullptr;
  const int status = libusb_wrap_sys_device(platform->context, static_cast<intptr_t>(fd), &raw);
  if (status < 0) return DeviceResult<std::unique_ptr<UsbBackend>>::Failure(UsbError(status));
  return Adopt(std::move(platform), std::move(descriptor_owner), std::move(reservation), Handle(raw, libusb_close));
}
#else
std::shared_ptr<UsbProvider> MakeDesktopUsbProvider() { return std::make_shared<DesktopUsb>(); }
#endif

} // namespace deviceio::detail

#endif
