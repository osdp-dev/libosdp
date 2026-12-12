---
lastUpdated: 2026-12-11
description: "Install LibOSDP for .NET — the LibOSDP NuGet package, its prebuilt native libraries and supported platforms, trimming and NativeAOT, and building the binding and its native library from source."
---
# Build and Install

The `LibOSDP` package is a managed binding over the LibOSDP C library. It
carries the native library prebuilt for every supported platform, so most users
install it and never compile anything. This page covers what the package
contains, the platforms it runs on, and building it from a source checkout.

## From NuGet (recommended)

```sh
dotnet add package LibOSDP
```

The package targets **.NET 10**. Its only managed dependency is
`Microsoft.Extensions.Logging.Abstractions`, for
[routing the library's logs](/dotnet/api#logging) into an `ILogger`.

## Supported platforms

The native library ships for these runtime identifiers, and .NET loads the one
matching the machine it runs on:

| OS | Runtime identifiers |
|---|---|
| Windows 10+ | `win-x64`, `win-arm64` |
| Linux, glibc 2.28+ | `linux-x64`, `linux-arm64` |
| Linux, glibc 2.31+ | `linux-arm` |
| Linux, musl (Alpine) | `linux-musl-x64`, `linux-musl-arm64` |
| macOS 12+ | `osx-arm64`, `osx-x64` |

A self-contained or RID-specific publish (`dotnet publish -r linux-arm64`)
copies just that platform's library next to the application.

## Trimming and NativeAOT

The binding calls the native library through function pointers and blittable
structures, with no runtime marshalling and no reflection, so it is trim-safe
and NativeAOT-compatible. An application published with
`<PublishAot>true</PublishAot>` needs no extra configuration.

## The native library and its ABI check

The binding lays out LibOSDP's command, event, channel and PD-info structures in
managed memory, so it must load a libosdp built with exactly the option set the
package ships. Before the first control panel or peripheral device is set up,
it asks the loaded library for its layout through `osdp_get_abi_info()`. A
library built with other options — a system libosdp that shadows the packaged
one, for instance — raises
[`OsdpAbiMismatchException`](/dotnet/api#errors) instead of corrupting memory.
Use the library from the package.

`Osdp.Version` and `Osdp.SourceInfo` report which native library was loaded and
the revision it was built from.

## From a source checkout

Building from source needs the .NET 10 SDK, CMake and a C compiler. Clone with
submodules, build the native library for your machine, and build the binding:

```sh
git clone https://github.com/osdp-dev/libosdp --recurse-submodules
cd libosdp
./scripts/dotnet-stage-native.sh
cd dotnet
dotnet build LibOSDP.slnx
```

`dotnet-stage-native.sh` builds libosdp with the option set the package ships
and places it in `dotnet/runtimes/<rid>/native/`, where the tests and examples
pick it up. It supports Linux (glibc or musl, x64 and Arm64), macOS and
Windows x64 under MSYS2.

Then, still in `dotnet/`, run the test suite and the examples — by default a
CP and a PD over a loopback link, or either one on a serial port:

```sh
dotnet test --solution LibOSDP.slnx
dotnet run --project ../examples/dotnet
dotnet run --project ../examples/dotnet -- cp /dev/ttyUSB0
```

The examples build against the checkout. To run them against a published
package instead, pass its version:

```sh
dotnet run --project ../examples/dotnet -p:LibOsdpPackageVersion=4.0.0
```

## Verify the install

```csharp
using LibOSDP;

Console.WriteLine($"LibOSDP {Osdp.Version}");
```

Reading `Osdp.Version` loads the native library and runs the ABI check, so a
version printed means the binding and its native library agree. Head to
[Getting Started](/dotnet/getting-started) for a first working app.
