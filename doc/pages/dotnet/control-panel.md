---
lastUpdated: 2026-12-11
description: "LibOSDP .NET control panel (CP) reference — the ControlPanel class, its lifecycle and refresh loop, events, command completion tasks, PD management, file transfer and transparent smart-card sessions."
---
# Control Panel

A **Control Panel** (CP) is the bus master: it polls one or more Peripheral
Devices, sends them commands, and receives their events. In .NET that role is
the [`ControlPanel`](#controlpanel) class. Each managed PD is described by a
[`PdInfo`](/dotnet/api#pdinfo) and addressed by its bus address throughout the
API.

## Lifecycle

1. **Construct** — `new ControlPanel(channel, pds)` with the
   [channel](/dotnet/api#channels) every PD shares and their `PdInfo` list.
2. **Subscribe** — attach an `EventReceived` handler.
3. **Run** — `RunAsync(token)` services the bus every
   `Osdp.RefreshInterval` (20 ms), well inside OSDP's 50 ms requirement. To
   drive the bus from your own loop instead, call `Refresh()` at least every
   50 ms.
4. **Wait for the link** — `WaitOnlineAsync` / `WaitSecureChannelAsync`
   return `true` once the PD is online or its secure channel is up, and
   `false` on timeout.
5. **Work** — submit commands with `SubmitCommandAsync` and handle events as
   they arrive.
6. **Dispose** — always. LibOSDP holds a handle to the `ControlPanel`, so it is
   never garbage collected without `Dispose()`, and disposing is what ends
   `RunAsync`.

```csharp
using var cp = new ControlPanel(channel, [new PdInfo(101) { Scbk = scbk }]);
cp.EventReceived += OnEvent;

using var stop = new CancellationTokenSource();
Task bus = cp.RunAsync(stop.Token);
await cp.WaitSecureChannelAsync(101, TimeSpan.FromSeconds(10));
...
stop.Cancel();
```

`RunAsync` ends with `OperationCanceledException` when its token is cancelled
and returns normally when the CP is disposed.

::: warning Handlers run on the refresh thread
`EventReceived` handlers, channel methods and file operations run on the
thread that is refreshing the bus, while the bus is locked. Keep them short,
and never block in one on a task that needs the bus to make progress. They
must not call `Refresh()` or `Dispose()`: both throw
`InvalidOperationException` there.
:::

An exception thrown by a handler, the channel or a file operation does not
escape into LibOSDP. It is collected and rethrown, as an `AggregateException`,
from the next `Refresh()` — so a `RunAsync` task faults with it.

## ControlPanel

<!-- csdoc:type:ControlPanel:members -->

## Events

A PD's events arrive through the `EventReceived` event, as an
`OsdpEventArgs` naming the PD's address and carrying the
[event record](/dotnet/events). Pattern matching gives you the fields of each
kind:

```csharp
cp.EventReceived += (_, e) =>
{
    switch (e.Event)
    {
        case CardReadEvent card:
            Console.WriteLine($"PD {e.Address}: card {Convert.ToHexString(card.Data)} ({card.Bits} bits)");
            break;
        case KeyPressEvent keys:
            Console.WriteLine($"PD {e.Address}: keys {Convert.ToHexString(keys.Data)}");
            break;
    }
};
```

<!-- csdoc:type:OsdpEventArgs -->

LibOSDP's own reports — PD online and offline, secure channel up and down,
multipart progress — reach `EventReceived` as a `NotificationEvent` only when
the PD's `PdInfo.Flags` include `OsdpFlags.EnableNotification`. `IsOnline`,
`IsSecureChannelActive` and the wait methods work either way. See
[Notifications](/dotnet/api#notifications).

## Command completion

`SubmitCommandAsync` queues a command and returns a
`Task<CompletionStatus>` that completes exactly once, when LibOSDP is done
with it:

| Status | Meaning |
|---|---|
| `Ok` | The PD acknowledged it, or answered with the expected reply. |
| `Failed` | The PD refused it, or the exchange failed. |
| `Flushed` | `FlushCommands` dropped it before it went out. |
| `Aborted` | The CP was disposed first. |

A command the PD cannot take now — it is offline, or the command needs a
secure channel that is not up — throws `OsdpException` at submission rather
than completing. An invalid command, such as text longer than the display
field, throws `ArgumentException`.

```csharp
CompletionStatus status = await cp.SubmitCommandAsync(101,
    new BuzzerCommand(Reader: 0, BuzzerControlCode.DefaultTone, OnCount: 2, OffCount: 2, RepCount: 3));
```

A command whose answer is data — a status query, a manufacturer command, a
biometric read — gets that answer as an event through `EventReceived`. See
[Commands](/dotnet/commands) for every command record and the event that
answers it.

A `KeysetCommand` completes once a session has settled the new key: `Ok` when
the PD uses it, `Failed` when the PD stays on its current key. Another one for
that PD is refused until then.

## Managing PDs

- `DisablePd` stops polling a PD, for instance while it is serviced, and
  `EnablePd` resumes it. `IsPdEnabled` reports the state once refreshed.
- `SetScbk` replaces a disabled PD's secure channel key, e.g. to try another
  key after a key rotation that never settled. See
  [Key Rotation](/libosdp/secure-channel#key-rotation).
- `SetFlag` / `ClearFlag` change a PD's [`OsdpFlags`](/dotnet/api#osdpflags)
  at run time, where LibOSDP allows it.
- `GetPdId` returns the identity the PD reported, `GetCapability` one
  capability it advertised, and `GetMetrics` its link counters.

## File transfer

To send a file to a PD, give the CP an
[`IFileOperations`](/dotnet/api#file-transfer) that reads it — before the bus
is first refreshed — and submit a `FileTransferCommand`. The command completes
when the transfer ends:

```csharp
cp.RegisterFileOperations(101, new FirmwareSource("firmware.bin"));
Task bus = cp.RunAsync(stop.Token);
...
CompletionStatus status = await cp.SubmitCommandAsync(101, new FileTransferCommand(FileId: 1));
```

`GetFileTransferStatus` reports progress while it runs, and
`Cancel(address, MpMsgType.FileTransfer)` asks it to stop.

## Smart cards (TRS)

Transparent Reader Support lets the CP talk to a smart card through the
reader. A `TrsStartCommand` opens a card session — a band — on one reader,
`TrsSendApduCommand`s exchange APDUs inside it, and a `TrsStopCommand`
closes it. Each APDU's answer arrives as a `TrsCardDataEvent` before its
command completes:

```csharp
var answers = new List<byte[]>();
cp.EventReceived += (_, e) =>
{
    if (e.Event is TrsCardDataEvent data)
        answers.Add(data.Apdu);
};

_ = cp.SubmitCommandAsync(101, new TrsStartCommand(Reader: 0));
CompletionStatus sent = await cp.SubmitCommandAsync(101,
    new TrsSendApduCommand(Reader: 0, Convert.FromHexString("00A4040007D276000085010100")));
await cp.SubmitCommandAsync(101, new TrsStopCommand(Reader: 0));
```

A reader that could not carry out an exchange answers with a
`TrsErrorEvent`, and that command completes as `Failed` while the session
stays open. `GetTrsMaxApduLength` says how large a C-APDU the link can carry.
For readers that do not announce cards on their own, `TrsScanEnable` watches
for one between sessions:

<!-- csdoc:type:TrsScanParams -->

See [Transparent Reader Support](/libosdp/smartcard#transparent-reader-support-trs)
for the whole flow.

## See also

- [Peripheral Device](/dotnet/peripheral-device) — the other end of the link.
- [Commands](/dotnet/commands) / [Events](/dotnet/events) — the message records.
- [Secure Channel](/libosdp/secure-channel) — how keying and install mode work.
