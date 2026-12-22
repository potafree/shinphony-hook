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
    // The host side of UDP media v1 from ../screen-host-core (C++20 behind
    // the C ABI in shs_udp.h), shared with the Windows and Linux hosts:
    // ChaCha20-Poly1305, Cauchy RS FEC, the pacer and the rate controller.
    // `core` is a link to ../screen-host-core; only the UDP sources build.
    .target(
      name: "ShsUdpCore",
      path: "Sources/ShsUdpCore",
      sources: [
        "core/src/udp_crypto.cpp", "core/src/udp_wire.cpp", "core/src/udp_fec.cpp", "core/src/udp_sharder.cpp",
        "core/src/udp_pacer.cpp", "core/src/udp_rate.cpp", "core/src/udp_session.cpp", "core/src/shs_udp.cpp",
      ],
      publicHeadersPath: "include",
      cxxSettings: [.headerSearchPath("core/include")]),
    // Tests only: the client side, to probe and open what the host sends.
    .target(
      name: "ShsUdpTestClient",
      dependencies: ["ShsUdpCore"],
      cxxSettings: [.headerSearchPath("../ShsUdpCore/core/include")]),
    .target(name: "ShinphonyScreenHost", dependencies: ["ShsUdpCore"]),
    .target(name: "ShinphonyScreenClient", dependencies: ["ShinphonyScreenHost"]),
    // The end-to-end target window (AppKit): its recorder and command line are
    // a library so they are tested without a window.
    .target(name: "ShinphonyE2ETarget"),
    .executableTarget(name: "e2e_target", dependencies: ["ShinphonyE2ETarget"]),
    .testTarget(name: "ShinphonyE2ETargetTests", dependencies: ["ShinphonyE2ETarget"]),
    .testTarget(name: "ShinphonyScreenHostTests",
                dependencies: ["ShinphonyScreenHost", "ShinphonyScreenClient", "ShsUdpCore", "ShsUdpTestClient"]),
  ],
  cxxLanguageStandard: .cxx20
)
