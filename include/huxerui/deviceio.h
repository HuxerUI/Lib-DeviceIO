#pragma once

/// @file
/// @brief USB host and asynchronous serial connections for HuxerUI.
///
/// Link HuxerUI::DeviceIO and register deviceio::Install in AppOptions::application_hooks. Obtain UsbHost or
/// Serial independently with UseService(). The DeviceIO C++ module exports the same API.
///
/// Create and await Tasks on the application's thread. Launch a Task from an event handler or committed Lifecycle
/// setup. Each asynchronous operation starts when its Task runs. Canceling the owning Task requests cancellation
/// and suppresses result delivery. Data already accepted by the transport may still reach the device, and settings
/// already applied may remain in effect. An operation slot becomes available after platform cleanup.
///
/// Windows, macOS, and Linux use system serial ports. Android API 23 and later use USB Host for CDC ACM serial.
/// Windows direct USB transfers require an accessible device interface such as one bound to WinUSB. A sandboxed
/// macOS application needs the USB entitlement. Linux uses the system's USB device permissions. iOS and Web
/// return DeviceErrorCode::Unsupported from both services.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <huxerui/app.h>
#include <huxerui/data.h>
#include <huxerui/task.h>

namespace huxerui::deviceio {

namespace detail {
class Catalog;
class UsbSession;
class SerialSession;
}

/// Portable device-operation failures. Canceling the owning Task suppresses delivery.
enum class DeviceErrorCode {
  /// The platform, device, interface, or requested setting does not support the operation.
  Unsupported,
  /// Obtain per-device USB approval before opening this device.
  PermissionRequired,
  /// The user declined approval or the system denied access.
  PermissionDenied,
  /// The resource or operation slot is occupied, including while an earlier connection is closing.
  Busy,
  /// A request parameter is invalid or does not identify a usable target in this connection.
  InvalidArgument,
  /// The application or the library closed the connection.
  Closed,
  /// The device was removed or the ID refers to a retired attachment.
  Disconnected,
  /// The operation reached its deadline.
  Timeout,
  /// The platform reported a transport failure without a more specific portable category.
  Io,
};

/// An operational failure with a portable category and diagnostic text.
struct DeviceError {
  /// Use this field for application decisions.
  DeviceErrorCode code = DeviceErrorCode::Io;
  /// Human-readable detail. The text may vary across platforms and library versions.
  std::string message;
};

/// @brief The owned result of a device operation that yields a value or a DeviceError.
///
/// Check Succeeded() before calling Value() or Error(). Use std::move(result).Value() to take ownership of an
/// open connection. For read and write operations, see ReadResult and WriteResult for partial transfer semantics.
/// @tparam T The success value type, or void when success carries no value.
template <class T> using DeviceResult = Result<T, DeviceError>;

/// @brief Options for one USB transfer or serial read or write.
struct IoOptions {
  /// Positive timeout measured from operation admission. An empty value omits the library deadline and the
  /// operation waits for the transport, Task cancellation, or connection termination. An admitted operation
  /// returns DeviceErrorCode::InvalidArgument for zero or negative timeouts.
  std::optional<std::chrono::milliseconds> timeout;
};

/// @brief The bytes received and the status of one read, including a partial read.
///
/// Inspect error even when bytes is nonempty. An operation can return both valid bytes and a timeout or
/// connection error. A successful serial read contains at least one byte.
struct ReadResult {
  /// Owned bytes confirmed by the transport. A successful USB read can return an empty buffer.
  Bytes bytes;
  /// Failure of the operation, or an empty value on success.
  std::optional<DeviceError> error;
};

/// @brief The accepted byte count and the status of one write, including a partial write.
///
/// Inspect error and count_exact before using bytes_transferred as an offset in protocols that permit retries.
/// When count_exact is false, retrying from bytes_transferred can duplicate data.
struct WriteResult {
  /// Bytes confirmed accepted by the transport. A failed write can still report progress.
  std::size_t bytes_transferred = 0;
  /// True if bytes_transferred is exact. False if only a lower bound is available.
  bool count_exact = true;
  /// Failure of the operation, or an empty value on success. A successful USB write can be short.
  std::optional<DeviceError> error;
};

/// @brief Library-assigned identity of a USB attachment, obtained from UsbHost::EnumerateAsync().
///
/// Refresh the list after unplugging or restarting the application. The same physical device can have a new ID
/// when plugged in again.
struct UsbDeviceId {
  /// Library-assigned token. Use a value from enumeration. Zero is the default value and identifies no attachment.
  std::uint64_t token = 0;

  bool operator==(const UsbDeviceId& other) const = default;
};

/// @brief USB device metadata available before opening. The snapshot confers no access.
struct UsbDeviceInfo {
  /// Identity to pass to UsbHost::RequestAccessAsync() and UsbHost::OpenAsync().
  UsbDeviceId id;
  /// Vendor ID from the USB device descriptor.
  std::uint16_t vendor_id = 0;
  /// Product ID from the USB device descriptor.
  std::uint16_t product_id = 0;
  /// Platform-supplied display name. It can be empty or shared by multiple devices.
  std::string name;

  bool operator==(const UsbDeviceInfo& other) const = default;
};

/// @brief Identifies one alternate setting in the configuration of an open USB device.
///
/// Obtain the pair from UsbConnection::Interfaces() and use it with that connection.
struct UsbInterfaceId {
  /// Interface number from bInterfaceNumber.
  std::uint8_t number = 0;
  /// Alternate setting number from bAlternateSetting.
  std::uint8_t alternate_setting = 0;

  bool operator==(const UsbInterfaceId& other) const = default;
};

/// USB transfer type reported by an endpoint descriptor.
enum class UsbTransferType { Control, Bulk, Interrupt, Isochronous };

/// Endpoint descriptor from one interface and alternate setting.
struct UsbEndpointInfo {
  /// Complete endpoint address, including bit 7 for IN. OUT addresses have bit 7 clear.
  std::uint8_t address = 0;
  /// Transfer type recorded by the endpoint descriptor.
  UsbTransferType type = UsbTransferType::Control;
  /// Maximum data bytes in one packet, excluding the USB descriptor's transaction multiplier.
  std::uint16_t max_packet_size = 0;
};

/// Snapshot of one interface's alternate setting and its endpoints.
struct UsbInterfaceInfo {
  /// Interface number and alternate setting to pass to UsbConnection::ClaimInterfaceAsync().
  UsbInterfaceId id;
  /// Interface class from bInterfaceClass.
  std::uint8_t class_code = 0;
  /// Interface subclass from bInterfaceSubClass.
  std::uint8_t subclass_code = 0;
  /// Interface protocol from bInterfaceProtocol.
  std::uint8_t protocol_code = 0;
  /// Endpoint descriptors for this alternate setting.
  std::vector<UsbEndpointInfo> endpoints;
};

/// EP0 control setup fields. The transfer method supplies wLength and validates the direction bit.
struct UsbControlSetup {
  /// USB bmRequestType. Bit 7 is set for IN and clear for OUT.
  std::uint8_t request_type = 0;
  /// USB bRequest. Its meaning depends on request_type.
  std::uint8_t request = 0;
  /// USB wValue, interpreted according to the request.
  std::uint16_t value = 0;
  /// USB wIndex. For an interface or endpoint recipient, the low byte identifies that recipient.
  std::uint16_t index = 0;
};

/// @brief Exclusive, move-only ownership of an open USB attachment within the library.
///
/// The connection owns claimed interfaces for its lifetime. Operations own their buffers and retain internal state
/// through platform completion. Destroying or replacing an owner initiates closing without blocking the application
/// thread. CloseAsync() waits for resource release. Tasks created before closing can still be awaited and observe the
/// terminal state. Call and await methods on the original application thread. A moved-from owner is closed.
///
/// This helper claims the selected interface and requests up to one packet from its Bulk or Interrupt IN endpoint.
/// Choose the interface ID and endpoint from Interfaces(). Keep the connection alive while awaiting the helper.
///
/// @code{.cpp}
/// #include <huxerui/deviceio.h>
///
/// using namespace huxerui;
/// using namespace deviceio;
/// using namespace std::chrono_literals;
///
/// Task<ReadResult> ReadEndpoint(UsbConnection& connection, UsbInterfaceId interface_id, UsbEndpointInfo endpoint) {
///   const auto claim = co_await connection.ClaimInterfaceAsync(interface_id);
///   if (!claim.Succeeded()) co_return ReadResult{.error = claim.Error()};
///
///   co_return co_await connection.ReadAsync(interface_id, endpoint.address, endpoint.max_packet_size,
///                                           {.timeout = 1s});
/// }
/// @endcode
class UsbConnection final {
public:
  UsbConnection(UsbConnection&& other) noexcept;
  UsbConnection& operator=(UsbConnection&& other) noexcept;
  ~UsbConnection();

  /// @brief Copies the interface descriptors from the configuration observed when the device was opened.
  /// @return One entry per alternate setting, with its endpoint descriptors. The snapshot remains readable
  /// after closing. A moved-from connection returns an empty vector.
  std::vector<UsbInterfaceInfo> Interfaces() const;

  /// @brief Claims an interface and selects its alternate setting while the connection is idle.
  ///
  /// Repeating an existing claim while idle succeeds. An overlapping operation or a different alternate setting
  /// of a claimed interface returns DeviceErrorCode::Busy. System-owned interfaces are left bound. Claims are
  /// released at close.
  /// @param interface_id Interface and alternate setting from Interfaces().
  /// @return A Task yielding success after the claim is active, or a DeviceError. An unknown interface or
  /// alternate setting returns DeviceErrorCode::InvalidArgument.
  Task<DeviceResult<void>> ClaimInterfaceAsync(UsbInterfaceId interface_id) const;

  /// @brief Receives bytes from a claimed Bulk or Interrupt IN endpoint.
  ///
  /// One operation per endpoint may be active at a time. An overlapping transfer returns DeviceErrorCode::Busy.
  /// @param interface_id Claimed interface and alternate setting containing the endpoint.
  /// @param address Complete endpoint address from Interfaces(), including the IN direction bit.
  /// @param max_bytes Positive upper bound on the number of returned bytes.
  /// @param options Timeout policy for this transfer.
  /// @return A Task yielding the received bytes and any error. Short transfers, including a zero-length packet,
  /// can succeed. An endpoint address of the wrong direction or from an unclaimed setting returns
  /// DeviceErrorCode::InvalidArgument. Unsupported endpoint types return DeviceErrorCode::Unsupported.
  Task<ReadResult> ReadAsync(UsbInterfaceId interface_id, std::uint8_t address,
                             std::size_t max_bytes, IoOptions options = {}) const;

  /// @brief Sends owned bytes to a claimed Bulk or Interrupt OUT endpoint.
  /// @param interface_id Claimed interface and alternate setting containing the endpoint.
  /// @param address Complete endpoint address from Interfaces(), with the IN direction bit clear.
  /// @param bytes Payload owned by the Task. An empty buffer submits a zero-length transfer.
  /// @param options Timeout policy for this transfer.
  /// @return A Task yielding the confirmed byte count and any error. A successful transfer can be short.
  /// An overlapping transfer on the same endpoint returns DeviceErrorCode::Busy. Endpoint validation follows
  /// the same rules as ReadAsync(), with the direction reversed.
  Task<WriteResult> WriteAsync(UsbInterfaceId interface_id, std::uint8_t address,
                               Bytes bytes, IoOptions options = {}) const;

  /// @brief Sends an IN control request and receives its data stage on EP0.
  ///
  /// Claim the target interface before issuing a request to an interface or one of its endpoints.
  /// One control request can be active on EP0 at a time.
  /// @param setup USB setup fields, with the IN direction bit set in UsbControlSetup::request_type.
  /// @param length Maximum data-stage length, used as wLength in the setup packet.
  /// @param options Timeout policy for this control transfer.
  /// @return A Task yielding the data-stage bytes and any error. Invalid direction or an unclaimed interface or
  /// endpoint recipient returns DeviceErrorCode::InvalidArgument. EP0 already in use returns DeviceErrorCode::Busy.
  Task<ReadResult> ControlInAsync(UsbControlSetup setup, std::uint16_t length,
                                  IoOptions options = {}) const;

  /// @brief Sends an OUT control request with an optional data stage on EP0.
  ///
  /// Claim the target interface before issuing a request to an interface or one of its endpoints.
  /// Standard SET_CONFIGURATION and SET_INTERFACE requests return DeviceErrorCode::InvalidArgument.
  /// @param setup USB setup fields, with the IN direction bit clear in UsbControlSetup::request_type.
  /// @param bytes Task-owned payload of at most 65,535 bytes. Its size becomes wLength. An empty buffer omits
  /// the data stage.
  /// @param options Timeout policy for this control transfer.
  /// @return A Task yielding the confirmed data-stage byte count and any error. The EP0 concurrency and recipient
  /// validation rules are the same as for ControlInAsync(), with the direction reversed.
  Task<WriteResult> ControlOutAsync(UsbControlSetup setup, Bytes bytes = {},
                                   IoOptions options = {}) const;

  /// @brief Closes the connection and waits for the interfaces and device handle to be released.
  ///
  /// Pending operations that still have a waiter complete with DeviceErrorCode::Closed, or
  /// DeviceErrorCode::Disconnected if removal was recorded first. Repeated calls wait for the same close.
  /// Canceling the wait after closure starts leaves teardown running.
  /// @return A Task that starts closure when awaited and completes without a value once resources are released.
  /// An already released or moved-from connection completes without further platform work.
  Task<void> CloseAsync() const;

private:
  explicit UsbConnection(std::shared_ptr<detail::UsbSession> session);
  std::shared_ptr<detail::UsbSession> session_;
  friend class detail::Catalog;
};

/// @brief Application service for USB discovery, per-device access, and opening connections.
///
/// Acquire through UseService<UsbHost>(). Call and await its operations on the original application thread.
/// To populate a device picker, await EnumerateAsync() and retain the ID of the device the user selects.
/// This example reads the selected device's standard device descriptor and closes the connection.
/// Await it from a HuxerUI Task launched by an event handler or Lifecycle setup.
///
/// @code{.cpp}
/// #include <huxerui/deviceio.h>
///
/// #include <utility>
///
/// using namespace huxerui;
/// using namespace deviceio;
/// using namespace std::chrono_literals;
///
/// Task<ReadResult> ReadDeviceDescriptor(UsbDeviceId selected_device) {
///   auto usb = UseService<UsbHost>();
///   const auto access = co_await usb->RequestAccessAsync(selected_device);
///   if (!access.Succeeded()) co_return ReadResult{.error = access.Error()};
///
///   auto opened = co_await usb->OpenAsync(selected_device);
///   if (!opened.Succeeded()) co_return ReadResult{.error = opened.Error()};
///
///   auto connection = std::move(opened).Value();
///   constexpr UsbControlSetup get_device_descriptor{
///       .request_type = 0x80,
///       .request = 0x06,
///       .value = 0x0100,
///   };
///   auto descriptor = co_await connection.ControlInAsync(get_device_descriptor, 18, {.timeout = 1s});
///   co_await connection.CloseAsync();
///   co_return descriptor;
/// }
/// @endcode
/// For endpoint I/O, use Interfaces() on the open connection, claim the chosen alternate setting, and pass the
/// corresponding endpoint address to UsbConnection::ReadAsync() or UsbConnection::WriteAsync().
class UsbHost final {
public:
  /// @brief Lists USB attachments visible to the platform without requesting access.
  /// @return A Task yielding device snapshots, an empty list when no devices are visible, or a DeviceError.
  /// An unsupported platform or an Android host without USB Host returns DeviceErrorCode::Unsupported.
  Task<DeviceResult<std::vector<UsbDeviceInfo>>> EnumerateAsync() const;

  /// @brief Requests access to a USB attachment without opening a connection.
  ///
  /// Android may show a system prompt. Approval applies to the current attachment and the system prompt can outlive
  /// a canceled Task. On desktop, the operation checks that the device is still attached. The system applies access
  /// controls when the device is opened or an interface is claimed.
  /// @param id Attachment selected from EnumerateAsync().
  /// @return A Task yielding success when Android has granted access or the desktop attachment is present.
  /// Explicit denial returns DeviceErrorCode::PermissionDenied. A retired attachment returns
  /// DeviceErrorCode::Disconnected.
  Task<DeviceResult<void>> RequestAccessAsync(UsbDeviceId id) const;

  /// @brief Opens a USB attachment without requesting permission or claiming interfaces.
  /// @param id Attachment selected from EnumerateAsync(). On Android, request access before opening.
  /// @return A Task yielding an owning UsbConnection or a DeviceError. Missing Android authorization returns
  /// DeviceErrorCode::PermissionRequired. A conflicting owner returns DeviceErrorCode::Busy. A retired attachment
  /// returns DeviceErrorCode::Disconnected.
  Task<DeviceResult<UsbConnection>> OpenAsync(UsbDeviceId id) const;

private:
  explicit UsbHost(const std::shared_ptr<detail::Catalog>& catalog);
  std::weak_ptr<detail::Catalog> catalog_;
  friend void Install(ApplicationContext& context);
};

/// @brief Library-assigned serial port identity, obtained from Serial::EnumerateAsync().
///
/// Refresh the list after unplugging or restarting the application.
struct SerialPortId {
  /// Library-assigned token. Use a value from enumeration. Zero is the default value and identifies no port.
  std::uint64_t token = 0;

  bool operator==(const SerialPortId& other) const = default;
};

/// @brief Snapshot of a serial port. Display names and port numbers can be reused after unplugging.
struct SerialPortInfo {
  /// Identity to pass to Serial::OpenAsync().
  SerialPortId id;
  /// Display name supplied by the platform. Use the ID to open the port.
  std::string name;

  bool operator==(const SerialPortInfo& other) const = default;
};

/// Portable parity modes. The platform and device may restrict valid setting combinations.
enum class Parity { None, Odd, Even };

/// Portable stop bit counts.
enum class StopBits { One, Two };

/// Serial line settings. Defaults to 115200 baud, eight data bits, no parity, and one stop bit.
struct SerialSettings {
  /// Positive baud rate. A rate the platform cannot apply returns Unsupported.
  std::uint32_t baud_rate = 115200;
  /// Number of data bits per character, from five through eight.
  std::uint8_t data_bits = 8;
  /// Parity mode applied to each character.
  Parity parity = Parity::None;
  /// Stop bits per character. The available combinations depend on data_bits and the platform.
  StopBits stop_bits = StopBits::One;
};

/// @brief Exclusive, move-only ownership of an open serial port.
///
/// One read and one write may overlap. A second operation in the same direction, or an operation during
/// reconfiguration, returns Busy. CloseAsync() waits for release. Destruction initiates the same teardown without
/// blocking the application thread. Call and await methods on the original application thread.
class SerialConnection final {
public:
  SerialConnection(SerialConnection&& other) noexcept;
  SerialConnection& operator=(SerialConnection&& other) noexcept;
  ~SerialConnection();

  /// @brief Applies line settings while the port is idle.
  ///
  /// If applying settings fails, the previous settings are retained or restored when possible. If the library
  /// closes the connection because restoration failed, the diagnostic includes the original configuration error.
  /// Await CloseAsync() to confirm resource release before reopening the port.
  /// @param settings Baud rate, data bits, parity, and stop bits to apply.
  /// @return A Task yielding success after the settings are applied or a DeviceError. Restoration failure that
  /// closes the connection returns DeviceErrorCode::Closed. Device removal during configuration or restoration
  /// returns DeviceErrorCode::Disconnected if removal is recorded before another closure. Invalid values return
  /// DeviceErrorCode::InvalidArgument, unsupported settings can return DeviceErrorCode::Unsupported, and
  /// overlapping operations return DeviceErrorCode::Busy.
  Task<DeviceResult<void>> ConfigureAsync(SerialSettings settings) const;

  /// @brief Waits for serial input and returns at least one byte on success.
  /// @param max_bytes Positive upper bound on the number of returned bytes.
  /// @param options Timeout policy for this read.
  /// @return A Task yielding the confirmed byte prefix and any error. A second pending read or an ongoing
  /// configuration returns DeviceErrorCode::Busy.
  Task<ReadResult> ReadAsync(std::size_t max_bytes, IoOptions options = {}) const;

  /// @brief Submits a serial byte buffer to the transport.
  ///
  /// Device and system queues can continue transmitting after a successful write.
  /// @param bytes Payload owned by the Task. An empty buffer succeeds without submitting I/O once the operation
  /// is admitted.
  /// @param options Timeout policy for this write.
  /// @return A Task yielding the count and any error. Success means the complete buffer was accepted.
  /// A second pending write or an ongoing configuration returns DeviceErrorCode::Busy.
  Task<WriteResult> WriteAsync(Bytes bytes, IoOptions options = {}) const;

  /// @brief Closes the connection and waits for the port to be released.
  ///
  /// Pending operations that still have a waiter complete with DeviceErrorCode::Closed, or
  /// DeviceErrorCode::Disconnected if removal was recorded first. Repeated calls wait for the same close.
  /// Canceling the wait after closure starts leaves teardown running.
  /// @return A Task that starts closure when awaited and completes without a value once resources are released.
  /// An already released or moved-from connection completes without further platform work.
  Task<void> CloseAsync() const;

private:
  explicit SerialConnection(std::shared_ptr<detail::SerialSession> session);
  std::shared_ptr<detail::SerialSession> session_;
  friend class detail::Catalog;
};

/// @brief Application service for discovering and opening serial ports.
///
/// Acquire through UseService<Serial>(). Call and await its operations on the original application thread.
/// The desktop backends use the operating system's serial driver. On Android, opening a CDC ACM port requests
/// USB access if needed.
///
/// Pass a port ID selected from EnumerateAsync(). The calling composition supplies the task scope and message
/// state with UseTaskScope() and UseState(std::string{}). The selected device must echo the test byte.
///
/// @code{.cpp}
/// #include <huxerui/deviceio.h>
/// #include <huxerui/huxerui.h>
///
/// #include <utility>
///
/// using namespace huxerui;
/// using namespace deviceio;
/// using namespace std::chrono_literals;
///
/// View SerialLoopback(SerialPortId selected_port, TaskScope tasks, State<std::string> message) {
///   auto serial = UseService<Serial>();
///
///   return Column {
///     Button("Send test byte").OnClick([serial, tasks, selected_port, message] {
///       tasks.Launch([serial, selected_port, message]() -> Task<void> {
///         auto opened = co_await serial->OpenAsync(selected_port, {.baud_rate = 115200});
///         if (!opened.Succeeded()) {
///           message = opened.Error().message;
///           co_return;
///         }
///
///         auto port = std::move(opened).Value();
///         constexpr IoOptions options{.timeout = 1s};
///         auto written = co_await port.WriteAsync(Bytes{std::byte{0x41}}, options);
///         if (written.error) {
///           message = written.error->message + " (" + std::to_string(written.bytes_transferred) +
///                     " bytes confirmed)";
///         } else {
///           auto received = co_await port.ReadAsync(1, options);
///           message = received.error ? received.error->message
///                                    : std::string("Received ") + std::to_string(received.bytes.size()) + " byte";
///         }
///         co_await port.CloseAsync();
///       });
///     }),
///     Text(message),
///   };
/// }
/// @endcode
class Serial final {
public:
  /// @brief Lists system serial ports on desktop and CDC ACM candidates on Android.
  ///
  /// Enumeration asks for no USB access. The complete USB interface pairing of an Android candidate is validated
  /// when the port is opened.
  /// @return A Task yielding port snapshots, an empty list when no ports are visible, or a DeviceError.
  Task<DeviceResult<std::vector<SerialPortInfo>>> EnumerateAsync() const;

  /// @brief Opens the selected port and applies line settings before yielding a connection.
  ///
  /// An existing library connection or a system-reported sharing conflict returns DeviceErrorCode::Busy. Some
  /// system drivers report access denied for an exclusive open. This is surfaced as DeviceErrorCode::PermissionDenied
  /// with diagnostic detail. Android USB Host and CDC ACM connections to the same physical attachment are mutually
  /// exclusive.
  /// @param id Port selected from EnumerateAsync().
  /// @param settings Initial baud rate, data bits, parity, and stop bits. Defaults to 115200 baud, 8N1.
  /// @return A Task yielding an owning SerialConnection after configuration succeeds, or a DeviceError.
  /// On Android, denying the permission prompt returns DeviceErrorCode::PermissionDenied and leaves the port closed.
  Task<DeviceResult<SerialConnection>> OpenAsync(SerialPortId id, SerialSettings settings = {}) const;

private:
  explicit Serial(const std::shared_ptr<detail::Catalog>& catalog);
  std::weak_ptr<detail::Catalog> catalog_;
  friend void Install(ApplicationContext& context);
};

/// @brief Installs the UsbHost and Serial application services.
///
/// Platform resources are acquired on demand. Application shutdown retires open connections.
/// @param context Installation context supplied by the application hook.
/// @pre Register once in AppOptions::application_hooks.
/// @code{.cpp}
/// #include <huxerui/deviceio.h>
/// #include <huxerui/huxerui.h>
///
/// using namespace huxerui;
///
/// View App() {
///   return Text("DeviceIO");
/// }
///
/// const Application application{
///     App,
///     {.application_hooks = {deviceio::Install}},
/// };
/// @endcode
void Install(ApplicationContext& context);

} // namespace deviceio
