---
lastUpdated: 2026-12-11
description: "LibOSDP .NET API reference — PdInfo, PdId and capabilities, the OsdpChannel transports, file transfer, metrics, logging, library notifications, exceptions, and the enumerations shared across the binding."
---
# API Reference

Everything documented here is in the `LibOSDP` namespace. This page covers the
supporting types both modes share — how you describe a PD, carry bytes over
the wire, transfer files, observe the link and handle errors — plus the
enumerations used throughout. The two device classes and the message records
have their own pages:

- [`ControlPanel`](/dotnet/control-panel) — the CP mode class.
- [`PeripheralDevice`](/dotnet/peripheral-device) — the PD mode class.
- [Commands](/dotnet/commands) and [Events](/dotnet/events) — the message records.

## Describing a PD

### PdInfo

`PdInfo` describes one peripheral device: its bus address, baud rate, flags,
secure channel key and identity. A CP is constructed from a list of them, one
per PD on the bus; a PD from a single one. Leaving `Scbk` unset disables the
secure channel; set `Flags = OsdpFlags.InstallMode` on a PD as well to let a
CP provision a key instead.

<!-- csdoc:type:PdInfo -->

### PdId

The identity a PD reports — vendor, model, serial number and firmware — set
on a PD through `PdInfo.Id` and read back on a CP with
[`GetPdId`](/dotnet/control-panel#managing-pds).

<!-- csdoc:type:PdId -->

## Capabilities

A PD advertises what it can do as a list of capabilities. Each pairs a
`Capability` function code with a compliance level and a number of items —
how many LEDs or output lines it has, for example. You pass them when
constructing a `PeripheralDevice`, and LibOSDP refuses commands outside them;
a CP reads one back with
[`GetCapability`](/dotnet/control-panel#managing-pds).

```csharp
PdCapability[] capabilities =
[
    new(Capability.OutputControl, ComplianceLevel: 1, NumItems: 1),
    new(Capability.LedControl, ComplianceLevel: 2, NumItems: 1),
    new(Capability.AudibleControl, ComplianceLevel: 1, NumItems: 1),
];
```

<!-- csdoc:type:PdCapability -->

<!-- csdoc:type:Capability -->

See [PD Capabilities](/protocol/pd-capabilities) for the protocol-level
meaning of each function code and its compliance levels.

## Channels

LibOSDP does not own the transport. An `OsdpChannel` moves bytes over your
wire and is handed to the device. LibOSDP calls it from the refresh loop, so
none of its methods may block. Two ship with the binding: `StreamChannel` for
anything that is a `Stream` (a serial port, a TCP connection), and
`LoopbackChannel` for a CP and PD in one process. For anything else, derive
from `OsdpChannel`.

<!-- csdoc:type:OsdpChannel -->

<!-- csdoc:type:StreamChannel -->

<!-- csdoc:type:LoopbackChannel -->

## File transfer

To transfer a file, implement `IFileOperations` on both sides — the CP reads
the file, the PD writes it — register it before the bus is first refreshed,
then submit a [`FileTransferCommand`](/dotnet/commands#file-transfer). A
sender that serves a byte array:

```csharp
sealed class FileSource(byte[] content) : IFileOperations
{
    public bool Open(int fileId, ref uint size)
    {
        size = (uint)content.Length;
        return true;
    }

    public int Read(Span<byte> buffer, uint offset)
    {
        int n = Math.Min(buffer.Length, content.Length - (int)offset);
        content.AsSpan((int)offset, n).CopyTo(buffer);
        return n;
    }

    public int Write(ReadOnlySpan<byte> buffer, uint offset) => -1;

    public void Close() { }
}
```

<!-- csdoc:type:IFileOperations -->

<!-- csdoc:type:FileTransferStatus -->

## Metrics

A snapshot of a link's counters, read with `GetMetrics`. Taking one resets
them.

<!-- csdoc:type:Metrics -->

## Library settings and logging

`Osdp` holds what is library-wide: the version of the native library, the
refresh interval `RunAsync` uses, and the logger.

LibOSDP logs nothing until you give it a logger. `Osdp.SetLogger` routes its
messages to any `Microsoft.Extensions.Logging` `ILogger`, filtered by a
minimum level. The setting is process-wide: LibOSDP has one logger for every
device. To log to the console, as here, add the
`Microsoft.Extensions.Logging.Console` package.

```csharp
using Microsoft.Extensions.Logging;

using ILoggerFactory factory = LoggerFactory.Create(b => b.AddConsole());
Osdp.SetLogger(factory.CreateLogger("LibOSDP"), LogLevel.Debug);
```

<!-- csdoc:type:Osdp -->

## Notifications

LibOSDP reports changes on a link — the PD going online or offline, the
secure channel coming up or down, multipart progress, the PD's identity, TRS
session state — as notifications. A CP receives them as a
`NotificationEvent` and a PD as a `NotificationCommand`, only when the PD's
`PdInfo.Flags` include `OsdpFlags.EnableNotification`:

```csharp
cp.EventReceived += (_, e) =>
{
    if (e.Event is NotificationEvent { Notification: PdStatusNotification { Online: var online } })
        Console.WriteLine($"PD {e.Address} is {(online ? "online" : "offline")}");
};
```

<!-- csdoc:type:OsdpNotification -->

<!-- csdoc:type:PdStatusNotification -->

<!-- csdoc:type:SecureChannelStatusNotification -->

<!-- csdoc:type:MultipartNotification -->

<!-- csdoc:type:PdIdNotification -->

<!-- csdoc:type:TrsStatusNotification -->

<!-- csdoc:type:NotificationType -->

<!-- csdoc:type:TrsSessionStatus -->

<!-- csdoc:type:TrsFailReason -->

## Errors

LibOSDP refusing an operation throws `OsdpException`. Invalid arguments throw
the standard `ArgumentException` family, and an exception your handler,
channel or file operations throw comes back from `Refresh()` — and so from the
`RunAsync` task — as an `AggregateException`.

<!-- csdoc:type:OsdpException -->

<!-- csdoc:type:OsdpAbiMismatchException -->

## Enumerations

These enums are shared across the API. The command- and event-specific ones —
control codes, colours, card and biometric formats — are documented with the
command or event that uses them.

### OsdpFlags

<!-- csdoc:type:OsdpFlags -->

### CompletionStatus

<!-- csdoc:type:CompletionStatus -->

### NakCode

<!-- csdoc:type:NakCode -->

### MpMsgType

The multipart operation families: what `ControlPanel.Cancel` takes, and what
a `MultipartNotification` reports.

<!-- csdoc:type:MpMsgType -->

### MpOutcome

<!-- csdoc:type:MpOutcome -->

## See also

- [Getting Started](/dotnet/getting-started) — install and a first app.
- [Control Panel](/dotnet/control-panel) / [Peripheral Device](/dotnet/peripheral-device) — the mode classes.
- [Commands](/dotnet/commands) / [Events](/dotnet/events) — the message records.
