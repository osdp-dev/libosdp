---
lastUpdated: 2026-12-11
description: "Get started with LibOSDP for .NET — install the LibOSDP NuGet package and build a minimal OSDP control panel or peripheral device in C#."
---
# .NET Getting Started

The `LibOSDP` NuGet package brings LibOSDP to .NET. It runs the same C engine
that ships inside embedded readers, so a .NET control panel or peripheral
device speaks exactly the protocol the hardware does. Commands and events are
C# records, and every submission returns a `Task` that completes when LibOSDP
is done with it.

## Install

```sh
dotnet add package LibOSDP
```

The package targets .NET 10 and carries prebuilt native libraries for Windows,
Linux and macOS, so there is nothing to compile. See
[Build and Install](/dotnet/build-and-install) for the platform list and for
building from source.

## A channel to talk over

LibOSDP does not own the transport. An
[`OsdpChannel`](/dotnet/api#channels) moves bytes over your wire and is handed
to the device. `StreamChannel` adapts any `Stream`, which covers a serial port
through the [System.IO.Ports](https://www.nuget.org/packages/System.IO.Ports)
package:

```sh
dotnet add package System.IO.Ports
```

```csharp
using System.IO.Ports;
using LibOSDP;

using var serial = new SerialPort("/dev/ttyUSB0", 115200);
serial.Open();
using var channel = new StreamChannel(serial.BaseStream);
```

On Windows the port is named like `COM3`. For a transport that is not a
stream, derive from `OsdpChannel`. To try LibOSDP with no hardware at all,
`LoopbackChannel.CreatePair()` links a CP and a PD inside one process.

## Control Panel mode

A Control Panel (CP) drives one or more Peripheral Devices (PDs). Each PD is
described by a [`PdInfo`](/dotnet/api#pdinfo). `RunAsync` services the bus in
the background until you cancel it, so the application never has to poll on a
timer.

```csharp
byte[] scbk = Convert.FromHexString("000102030405060708090A0B0C0D0E0F");
using var cp = new ControlPanel(channel, [new PdInfo(101) { Scbk = scbk }]);

cp.EventReceived += (_, e) =>
{
    if (e.Event is CardReadEvent card)
        Console.WriteLine($"PD {e.Address} read card {Convert.ToHexString(card.Data)}");
};

using var stop = new CancellationTokenSource();
Console.CancelKeyPress += (_, e) =>
{
    e.Cancel = true;
    stop.Cancel();
};
Task bus = cp.RunAsync(stop.Token);

if (await cp.WaitSecureChannelAsync(101, TimeSpan.FromSeconds(10), stop.Token))
{
    // Counts are in units of 100 ms. Reader 0 is the PD itself.
    var green = new TemporaryLedParams(TemporaryLedControlCode.Set, OnCount: 5, OffCount: 5,
                                       OnColor: LedColor.Green, OffColor: LedColor.Black, TimerCount: 30);
    CompletionStatus status = await cp.SubmitCommandAsync(101, new LedCommand(Reader: 0, LedNumber: 0, Temporary: green));
    Console.WriteLine($"LED command: {status}");
}
```

The full CP surface is on the [Control Panel](/dotnet/control-panel) page. The
commands you submit are documented in [Commands](/dotnet/commands); the events
you receive in [Events](/dotnet/events).

## Peripheral Device mode

A Peripheral Device (PD) answers a CP. Describe it with a `PdInfo`, declare
its [capabilities](/dotnet/api#capabilities), and set a command handler that
decides how each command is answered.

```csharp
PdCapability[] capabilities =
[
    new(Capability.LedControl, ComplianceLevel: 1, NumItems: 1),
    new(Capability.Readers, ComplianceLevel: 1, NumItems: 1),
];
byte[] scbk = Convert.FromHexString("000102030405060708090A0B0C0D0E0F");
using var pd = new PeripheralDevice(channel, new PdInfo(101) { Scbk = scbk }, capabilities);

pd.CommandHandler = command => command switch
{
    LedCommand led => DriveLed(led),
    BioReadCommand => CommandReply.Reject(NakCode.BioType),
    _ => CommandReply.Ack,
};

using var stop = new CancellationTokenSource();
Task bus = pd.RunAsync(stop.Token);

// A 26-bit Wiegand card read on the PD's own reader. Bits is the card length
// in bits; Data holds them padded out to whole bytes.
var card = new CardReadEvent(ReaderNo: 0, CardFormat.Wiegand, Data: [0x12, 0x34, 0x56, 0x40], Bits: 26);
await pd.SubmitEventAsync(card);

static CommandReply DriveLed(LedCommand led)
{
    Console.WriteLine($"LED {led.LedNumber}: {led.Temporary?.OnColor}");
    return CommandReply.Ack;
}
```

The full PD surface and the command-handler contract are on the
[Peripheral Device](/dotnet/peripheral-device) page.

## Full examples

Runnable versions of both apps, and of a CP and PD talking over a loopback
link, are in the LibOSDP repository under
[`examples/dotnet/`](https://github.com/osdp-dev/libosdp/tree/master/examples/dotnet).

## Where to next

- [Build and Install](/dotnet/build-and-install) — platforms, native libraries, building from source.
- [Control Panel](/dotnet/control-panel) / [Peripheral Device](/dotnet/peripheral-device) — the two modes in depth.
- [Commands](/dotnet/commands) and [Events](/dotnet/events) — the message records.
- [API Reference](/dotnet/api) — `PdInfo`, capabilities, channels, file transfer, logging, notifications and enums.
