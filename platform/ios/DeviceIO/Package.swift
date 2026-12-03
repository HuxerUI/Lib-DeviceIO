// swift-tools-version: 5.9

import PackageDescription

let package = Package(
    name: "DeviceIO",
    platforms: [
        .iOS(.v15),
    ],
    products: [
        .library(
            name: "DeviceIO",
            targets: ["DeviceIO"]
        ),
    ],
    targets: [
        .target(name: "DeviceIO"),
    ]
)
