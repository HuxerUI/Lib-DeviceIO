// Re-export the public header under the stable DeviceIO module name.

module;

#include <typeinfo>
#include <huxerui/deviceio.h>

export module huxerui.deviceio;

export import huxerui;

export namespace huxerui::deviceio {
    using huxerui::deviceio::DeviceErrorCode;
    using huxerui::deviceio::DeviceError;
    using huxerui::deviceio::DeviceResult;
    using huxerui::deviceio::IoOptions;
    using huxerui::deviceio::ReadResult;
    using huxerui::deviceio::WriteResult;
    using huxerui::deviceio::UsbDeviceId;
    using huxerui::deviceio::UsbDeviceInfo;
    using huxerui::deviceio::UsbInterfaceId;
    using huxerui::deviceio::UsbTransferType;
    using huxerui::deviceio::UsbEndpointInfo;
    using huxerui::deviceio::UsbInterfaceInfo;
    using huxerui::deviceio::UsbControlSetup;
    using huxerui::deviceio::UsbConnection;
    using huxerui::deviceio::UsbHost;
    using huxerui::deviceio::SerialPortId;
    using huxerui::deviceio::SerialPortInfo;
    using huxerui::deviceio::Parity;
    using huxerui::deviceio::StopBits;
    using huxerui::deviceio::SerialSettings;
    using huxerui::deviceio::SerialConnection;
    using huxerui::deviceio::Serial;
    using huxerui::deviceio::Install;
}
