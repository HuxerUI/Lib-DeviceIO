# libusb

The unmodified libusb source files, authors, and license in this directory come from the upstream
[libusb 1.0.30 release](https://github.com/libusb/libusb/releases/tag/v1.0.30).
The release archive has SHA-256 `fea36f34f9156400209595e300840767ab1a385ede1dc7ee893015aea9c6dbaf`.

Lib-DeviceIO compiles the USB backend with these files so application builds do not need to discover
a host installation of libusb while cross-compiling. The top-level `config.h` selects the configuration
for each build platform. See [COPYING](COPYING) for the upstream license and distribution terms.
