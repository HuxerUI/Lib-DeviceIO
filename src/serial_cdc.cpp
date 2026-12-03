#include "device_io_internal.h"

#if defined(__ANDROID__)

#include <algorithm>
#include <utility>

namespace huxerui::deviceio::detail {

namespace {

using Code = DeviceErrorCode;
using BackendResult = DeviceResult<std::unique_ptr<SerialBackend>>;

constexpr std::uint8_t cdc_interface_request = 0x21;
constexpr std::uint8_t set_line_coding = 0x20;
constexpr std::uint8_t set_control_line_state = 0x22;
constexpr std::size_t transfer_chunk = 16 * 1024;

class CdcSerial final : public SerialBackend {
public:
  CdcSerial(std::unique_ptr<UsbBackend> transport, UsbInterfaceId control,
            UsbEndpointInfo input, UsbEndpointInfo output)
      : transport_(std::move(transport)), control_(control), input_(input), output_(output) {}

  DeviceResult<void> Configure(SerialSettings settings) override {
    const auto baud = settings.baud_rate;
    const auto parity = settings.parity == Parity::None ? 0 : (settings.parity == Parity::Odd ? 1 : 2);
    const Bytes coding{std::byte(baud & 0xff), std::byte((baud >> 8) & 0xff),
                       std::byte((baud >> 16) & 0xff), std::byte((baud >> 24) & 0xff),
                       std::byte(settings.stop_bits == StopBits::Two ? 2 : 0),
                       std::byte(parity), std::byte(settings.data_bits)};
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    auto result = transport_->ControlOut(
        {cdc_interface_request, set_line_coding, 0, control_.number}, coding, deadline, {});
    if (result.error) return DeviceResult<void>::Failure(std::move(*result.error));
    if (result.bytes_transferred != coding.size()) {
      return DeviceResult<void>::Failure(Error(Code::Io, "The device did not acknowledge all CDC line settings"));
    }
    if (!configured_) {
      auto lines = transport_->ControlOut(
          {cdc_interface_request, set_control_line_state, 0x03, control_.number}, {}, deadline, {});
      if (lines.error) return DeviceResult<void>::Failure(std::move(*lines.error));
      configured_ = true;
    }
    return DeviceResult<void>::Success();
  }

  ReadResult Read(std::size_t limit, Deadline deadline, std::stop_token stop) override {
    if (stop.stop_requested()) return {{}, TerminalError(Code::Closed)};
    if (!pending_.empty()) return {TakePending(limit), {}};
    // One complete packet must let a serial reader progress even when the device sends no short packet.
    while (!stop.stop_requested()) {
      auto result = transport_->Read(input_, input_.max_packet_size, deadline, stop);
      if (result.bytes.size() > limit) {
        pending_.assign(result.bytes.begin() + limit, result.bytes.end());
        result.bytes.resize(limit);
      }
      if (result.error || !result.bytes.empty()) return result;
    }
    return {{}, TerminalError(Code::Closed)};
  }

  WriteResult Write(const Bytes& bytes, Deadline deadline, std::stop_token stop) override {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      const auto chunk = std::span(bytes).subspan(offset, std::min(transfer_chunk, bytes.size() - offset));
      auto result = transport_->Write(output_, chunk, deadline, stop);
      offset += result.bytes_transferred;
      if (result.error) return {offset, result.count_exact, std::move(result.error)};
      if (result.bytes_transferred == 0) return {offset, true, Error(Code::Io, "The CDC data endpoint made no progress")};
    }
    return {offset, true, {}};
  }

private:
  Bytes TakePending(std::size_t limit) {
    const auto count = std::min(limit, pending_.size());
    Bytes part(pending_.begin(), pending_.begin() + count);
    pending_.erase(pending_.begin(), pending_.begin() + count);
    return part;
  }

  std::unique_ptr<UsbBackend> transport_;
  UsbInterfaceId control_;
  UsbEndpointInfo input_;
  UsbEndpointInfo output_;
  Bytes pending_;
  bool configured_ = false;
};

} // namespace

BackendResult OpenCdc(std::unique_ptr<UsbBackend> backend, std::uint8_t control_number) {
  auto pair = backend->CdcInterfaces(control_number);
  if (!pair.Succeeded()) return BackendResult::Failure(pair.Error());
  const auto [control, data] = pair.Value();
  for (auto id : {control, data}) {
    auto claim = backend->Claim(id);
    if (!claim.Succeeded()) return BackendResult::Failure(claim.Error());
  }
  const auto interfaces = backend->Interfaces();
  const auto interface = std::ranges::find(interfaces, data, &UsbInterfaceInfo::id);
  const auto bulk = [&](bool input) {
    return *std::ranges::find_if(interface->endpoints, [&](const auto& endpoint) {
      return endpoint.type == UsbTransferType::Bulk && endpoint.max_packet_size > 0 &&
             ((endpoint.address & 0x80) != 0) == input;
    });
  };
  return BackendResult::Success(std::make_unique<CdcSerial>(std::move(backend), control, bulk(true), bulk(false)));
}

} // namespace deviceio::detail

#endif
