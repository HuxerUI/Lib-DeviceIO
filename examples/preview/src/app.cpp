#include <huxerui/deviceio.h>
#include <huxerui/huxerui.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>

namespace {

using namespace huxerui;
using namespace huxerui::deviceio;
using namespace std::chrono_literals;

std::string Describe(const DeviceError& error) {
  switch (error.code) {
    case DeviceErrorCode::PermissionRequired: return "USB access is required.";
    case DeviceErrorCode::PermissionDenied: return "Access was denied.";
    case DeviceErrorCode::Disconnected: return "Device disconnected. Refresh to reconnect.";
    case DeviceErrorCode::Busy: return "The device or operation is busy.";
    case DeviceErrorCode::Closed: return "The connection was closed.";
    case DeviceErrorCode::Timeout: return "The transfer timed out.";
    default: return error.message;
  }
}

std::string HexNumber(unsigned value, std::size_t digits) {
  constexpr char characters[] = "0123456789ABCDEF";
  std::string result(digits, '0');
  for (auto position = result.rbegin(); position != result.rend(); ++position) {
    *position = characters[value & 0xf];
    value >>= 4;
  }
  return result;
}

std::string Hex(const Bytes& bytes) {
  std::string text;
  const auto shown = std::min<std::size_t>(bytes.size(), 64);
  for (std::size_t i = 0; i < shown; ++i) {
    if (i) text += ' ';
    text += HexNumber(std::to_integer<unsigned>(bytes[i]), 2);
  }
  if (shown < bytes.size()) text += " …";
  return text;
}

std::string ShowRead(const ReadResult& result) {
  std::string text;
  if (!result.bytes.empty() || !result.error) {
    text = "Received " + std::to_string(result.bytes.size()) + " bytes";
    if (!result.bytes.empty()) text += "\n" + Hex(result.bytes);
  }
  if (result.error) {
    if (!text.empty()) text += '\n';
    text += Describe(*result.error);
  }
  return text;
}

[[huxerui::composable]]
View SerialPanel() {
  auto serial = UseService<Serial>();
  auto tasks = UseTaskScope();
  auto ports = UseState(std::vector<SerialPortInfo>{});
  auto port = UseState(std::shared_ptr<SerialConnection>{});
  auto pending = UseState(TaskHandle{});
  auto busy = UseState(false);
  auto reading = UseState(false);
  auto text = UseState(TextEditingValue::FromText("DeviceIO loopback"));
  auto status = UseState(std::string{});

  auto refresh = [=] {
    tasks.Launch([=]() -> Task<void> {
      auto result = co_await serial->EnumerateAsync();
      if (result.Succeeded()) {
        ports = std::move(result).Value();
        status = ports->empty() ? "No serial ports found." : "Choose a serial port.";
      } else {
        ports = std::vector<SerialPortInfo>{};
        status = Describe(result.Error());
      }
    });
  };

  auto open = [=](SerialPortId id) {
    busy = true;
    pending = tasks.Launch([=]() -> Task<void> {
      auto result = co_await serial->OpenAsync(id, SerialSettings{});
      if (result.Succeeded()) {
        port = std::make_shared<SerialConnection>(std::move(result).Value());
        status = "Serial port open at 115200 baud, 8N1.";
      } else {
        status = Describe(result.Error());
      }
      busy = false;
    });
  };

  const std::vector<SerialPortInfo>& listed = ports;
  const std::shared_ptr<SerialConnection> connection = port;
  return Column {
    Text("Serial", TextRole::Title),
    Button("Refresh serial ports").OnClick(refresh).With(Enabled{!busy}),
    ForEach(listed, [=](const SerialPortInfo& entry) {
      return Button(entry.name).OnClick([open, id = entry.id] { open(id); })
          .With(Enabled{!busy && !connection}).Key(entry.id.token);
    }),
    TextField(text).OnChanged([text](const TextEditingValue& value) { text = value; }),
    Flow {
      Button("Write").OnClick([=] {
        const TextEditingValue value = text;
        Bytes bytes;
        for (const auto character : value.text) bytes.push_back(std::byte(static_cast<unsigned char>(character)));
        tasks.Launch([=, payload = std::move(bytes)]() mutable -> Task<void> {
          auto written = co_await connection->WriteAsync(std::move(payload), {.timeout = 3s});
          const auto count = std::to_string(written.bytes_transferred);
          status = written.error ? Describe(*written.error) + "\nConfirmed bytes: " + count
                                 : "Wrote " + count + " bytes.";
        });
      }).With(Enabled{static_cast<bool>(connection) && (!busy || reading)}),
      Button("Read").OnClick([=] {
        busy = true;
        reading = true;
        pending = tasks.Launch([=]() -> Task<void> {
          auto result = co_await connection->ReadAsync(4096);
          status = ShowRead(result);
          reading = false;
          busy = false;
        });
      }).With(Enabled{static_cast<bool>(connection) && !busy}),
      Button("Cancel").OnClick([=] {
        pending->Cancel();
        reading = false;
        busy = false;
        status = "Canceled.";
      }).With(Enabled{busy}),
      Button("Close").OnClick([=] {
        tasks.Launch([=]() -> Task<void> {
          co_await connection->CloseAsync();
          port = std::shared_ptr<SerialConnection>{};
          status = "Serial port closed.";
        });
      }).With(Enabled{static_cast<bool>(connection) && (!busy || reading)}),
    }.With(Spacing(8.0F)),
    Text(status),
  }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View UsbPanel() {
  auto host = UseService<UsbHost>();
  auto tasks = UseTaskScope();
  auto devices = UseState(std::vector<UsbDeviceInfo>{});
  auto device = UseState(std::shared_ptr<UsbConnection>{});
  auto pending = UseState(TaskHandle{});
  auto busy = UseState(false);
  auto status = UseState(std::string{});

  auto refresh = [=] {
    tasks.Launch([=]() -> Task<void> {
      auto result = co_await host->EnumerateAsync();
      if (result.Succeeded()) {
        devices = std::move(result).Value();
        status = devices->empty() ? "No USB devices found." : "Choose a USB device.";
      } else {
        devices = std::vector<UsbDeviceInfo>{};
        status = Describe(result.Error());
      }
    });
  };

  auto open = [=](UsbDeviceId id) {
    busy = true;
    pending = tasks.Launch([=]() -> Task<void> {
      auto access = co_await host->RequestAccessAsync(id);
      if (access.Succeeded()) {
        auto opened = co_await host->OpenAsync(id);
        if (opened.Succeeded()) {
          device = std::make_shared<UsbConnection>(std::move(opened).Value());
          status = "USB device open.";
        } else {
          status = Describe(opened.Error());
        }
      } else {
        status = Describe(access.Error());
      }
      busy = false;
    });
  };

  const std::vector<UsbDeviceInfo>& listed = devices;
  const std::shared_ptr<UsbConnection> connection = device;
  const auto interfaces = connection ? connection->Interfaces() : std::vector<UsbInterfaceInfo>{};
  return Column {
    Text("USB Host", TextRole::Title),
    Button("Refresh USB devices").OnClick(refresh).With(Enabled{!busy}),
    ForEach(listed, [=](const UsbDeviceInfo& entry) {
      return Button(HexNumber(entry.vendor_id, 4) + ":" + HexNumber(entry.product_id, 4) + " " + entry.name)
          .OnClick([open, id = entry.id] { open(id); }).With(Enabled{!busy && !connection}).Key(entry.id.token);
    }),
    ForEach(interfaces, [=](const UsbInterfaceInfo& interface) {
      return Column {
        Text("Interface " + std::to_string(interface.id.number) + " · setting " +
             std::to_string(interface.id.alternate_setting)),
        ForEach(interface.endpoints, [=](const UsbEndpointInfo& endpoint) -> View {
          const auto label = "Endpoint 0x" + HexNumber(endpoint.address, 2) + " · " +
                             std::to_string(endpoint.max_packet_size) + " bytes per packet";
          if ((endpoint.address & 0x80) != 0 &&
              (endpoint.type == UsbTransferType::Bulk || endpoint.type == UsbTransferType::Interrupt)) {
            return Button("Read " + label).OnClick([=, id = interface.id, selected = endpoint] {
              busy = true;
              pending = tasks.Launch([=]() -> Task<void> {
                auto claimed = co_await connection->ClaimInterfaceAsync(id);
                if (claimed.Succeeded()) {
                  status = ShowRead(co_await connection->ReadAsync(id, selected.address, selected.max_packet_size,
                                                                   {.timeout = 3s}));
                } else {
                  status = Describe(claimed.Error());
                }
                busy = false;
              });
            }).With(Enabled{!busy});
          }
          return Text(label);
        }),
      }.With(Spacing(4.0F));
    }),
    Flow {
      Button("Read device descriptor").OnClick([=] {
        busy = true;
        pending = tasks.Launch([=]() -> Task<void> {
          constexpr UsbControlSetup get_descriptor{0x80, 6, 0x0100, 0};
          status = ShowRead(co_await connection->ControlInAsync(get_descriptor, 18, {.timeout = 3s}));
          busy = false;
        });
      }).With(Enabled{static_cast<bool>(connection) && !busy}),
      Button("Cancel").OnClick([=] {
        pending->Cancel();
        busy = false;
        status = "Canceled.";
      }).With(Enabled{busy}),
      Button("Close").OnClick([=] {
        tasks.Launch([=]() -> Task<void> {
          co_await connection->CloseAsync();
          device = std::shared_ptr<UsbConnection>{};
          status = "USB device closed.";
        });
      }).With(Enabled{static_cast<bool>(connection)}),
    }.With(Spacing(8.0F)),
    Text(status),
  }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

View App() {
  return ScrollView(Column {
    SerialPanel(),
    UsbPanel(),
  }.With(Padding(20.0F), Spacing(24.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

} // namespace

const huxerui::Application application{
    App,
    {
        .window = {.title = "DeviceIO Preview"},
        .application_hooks = {huxerui::deviceio::Install},
    }
};
