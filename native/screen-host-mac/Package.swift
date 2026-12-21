// swift-tools-version: 5.9
import PackageDescription

let package = Package(
  name: "ShinphonyScreenHost",
  platforms: [.macOS("12.3")],
  products: [
    .library(name: "ShinphonyScreenHost", targets: ["ShinphonyScreenHost"]),
    .library(name: "ShinphonyScreenClient", targets: ["ShinphonyScreenClient"]),
    .executable(name: "e2e_target", targets: ["e2e_target"]),
  ],
  targets: [
    .target(name: "ShinphonyScreenHost"),
    .target(name: "ShinphonyScreenClient", dependencies: ["ShinphonyScreenHost"]),
    // The end-to-end target window (AppKit): its recorder and command line are
    // a library so they are tested without a window.
    .target(name: "ShinphonyE2ETarget"),
    .executableTarget(name: "e2e_target", dependencies: ["ShinphonyE2ETarget"]),
    .testTarget(name: "ShinphonyE2ETargetTests", dependencies: ["ShinphonyE2ETarget"]),
    .testTarget(name: "ShinphonyScreenHostTests", dependencies: ["ShinphonyScreenHost", "ShinphonyScreenClient"]),
  ]
)
