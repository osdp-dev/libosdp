---
lastUpdated: 2026-12-11
description: "LibOSDP .NET peripheral device (PD) reference — the PeripheralDevice class, its lifecycle, the command-handler contract for acknowledging, answering or NAKing commands, reporting events, install mode and receiving files."
---
# Peripheral Device

A **Peripheral Device** (PD) is the follower on the bus: it answers a Control
Panel's commands and reports events such as card reads and key presses. In
.NET that role is the [`PeripheralDevice`](#peripheraldevice) class. A PD is
described by one [`PdInfo`](/dotnet/api#pdinfo) and the
[capabilities](/dotnet/api#capabilities) that tell the CP what it can do;
LibOSDP refuses commands outside them on its own.

## Lifecycle

1. **Construct** — `new PeripheralDevice(channel, info, capabilities)`.
2. **Set the handler** — assign `CommandHandler`. Without one, every command
   is acknowledged.
3. **Run** — `RunAsync(token)`, or `Refresh()` at least every 50 ms from your
   own loop.
4. **Wait for the link** — `WaitOnlineAsync` / `WaitSecureChannelAsync`
   return `false` on timeout; `IsOnline` and `IsSecureChannelActive` report
   the current state.
5. **Work** — answer commands in the handler and report events with
   `SubmitEventAsync`.
6. **Dispose** — always: LibOSDP holds a handle to the device, so it is never
   garbage collected without `Dispose()`.

```csharp
using var pd = new PeripheralDevice(channel, new PdInfo(101) { Scbk = scbk }, capabilities);
pd.CommandHandler = Answer;

using var stop = new CancellationTokenSource();
Task bus = pd.RunAsync(stop.Token);
await pd.WaitSecureChannelAsync(TimeSpan.FromSeconds(30));
...
stop.Cancel();
```

::: warning The handler runs on the refresh thread
`CommandHandler` runs on the thread refreshing the link, while it is locked.
Keep it short — the CP is waiting for the reply — and guard any state it
shares with the rest of the application. It must not call `Refresh()` or
`Dispose()`. An exception it throws NAKs the command and is rethrown, in an
`AggregateException`, from the next `Refresh()`.
:::

## The command handler

LibOSDP calls `CommandHandler` for each command the CP sends, with the
[command record](/dotnet/commands). The `CommandReply` it returns decides the
reply:

- **`CommandReply.Ack`** — accept the command.
- **`CommandReply.Reject(code)`** — decline it with a
  [`NakCode`](/dotnet/api#nakcode).
- **`CommandReply.WithAnswer(command)`** — accept it and answer with data.
  The answer is the same kind of command, filled in: a `StatusCommand` query
  is answered with a `StatusCommand` carrying the report.

```csharp
CommandReply Answer(OsdpCommand command) => command switch
{
    StatusCommand query => CommandReply.WithAnswer(query with { Report = ReadInputs() }),
    LedCommand led => DriveLed(led),
    BioReadCommand => CommandReply.Reject(NakCode.BioType),
    _ => CommandReply.Ack,
};
```

<!-- csdoc:type:CommandHandler -->

<!-- csdoc:type:CommandReply -->

### Answering with an event

Commands whose reply is its own message — `ManufacturerCommand`,
`BioReadCommand`, `BioMatchCommand`, the PIV commands and the TRS card
commands — are answered by submitting the matching event. Submitted from
inside the handler, the event goes out as the reply to that command:

```csharp
pd.CommandHandler = command =>
{
    if (command is ManufacturerCommand mfg)
        _ = pd.SubmitEventAsync(new ManufacturerReplyEvent(mfg.VendorCode, Process(mfg.Data)));
    return CommandReply.Ack;
};
```

Submitted later instead, it reaches the CP on a following poll.

## PeripheralDevice

<!-- csdoc:type:PeripheralDevice:members -->

## Reporting events

A PD reports card reads, key presses and status changes by submitting an
[event record](/dotnet/events). The returned task completes once LibOSDP is
done with the event, as a [`CompletionStatus`](/dotnet/api#completionstatus):
`Ok` once sent, `Flushed` if `FlushEvents` dropped it first, `Aborted` if
the device was disposed.

```csharp
CompletionStatus status = await pd.SubmitEventAsync(
    new CardReadEvent(ReaderNo: 0, CardFormat.Wiegand, Data: card, Bits: 26));
```

LibOSDP checks the event against what the PD advertised and throws
`OsdpException` for one it cannot send, such as a status report longer than
the capability declares.

A PD bridging a smart-card reader advertises `Capability.SmartCard`, answers
each `TrsSendApduCommand` with a `TrsCardDataEvent` (or a `TrsErrorEvent`),
and reports a card entering the field with a `TrsCardInfoEvent`. Before
answering, `GetTrsMaxApduLength` says how long an R-APDU the CP can take. See
[Transparent Reader Support](/libosdp/smartcard#transparent-reader-support-trs).

## Install mode and secure channel

A `PdInfo` without an `Scbk` **disables the secure channel**: the PD
advertises no communication security and the link runs in plain text. Set a
16-byte `Scbk` to fix the key ahead of time.

To let a CP provision the key instead, set `Flags = OsdpFlags.InstallMode`
and leave `Scbk` unset, and set the same flag on the CP. The PD then brings the channel up on the well-known
SCBK-Default just long enough to receive a real key from the CP, and leaves
install mode once it has one. This is a provisioning-time mode — see
[Install Mode](/libosdp/secure-channel#install-mode) for the full keying
model.

```csharp
var info = new PdInfo(101) { Flags = OsdpFlags.InstallMode };
```

The new key reaches the command handler as a `KeysetCommand`. Persist it
before acknowledging, so the PD comes back up on it; rejecting the command
drops the key. Outside install mode, a key rotation reaches the handler only
once a session on the new key has carried a verified command, and until then
the PD keeps its current key.

## Receiving files

To accept a file transfer, give the PD an
[`IFileOperations`](/dotnet/api#file-transfer) that stores it, before the link
is first refreshed:

```csharp
pd.RegisterFileOperations(new FirmwareSink(updateDirectory));
```

Its `TryFinish` is called after the last byte, and again on each keep-alive
while it returns `false`, so the PD can verify or install the file without
holding up the link.

## See also

- [Control Panel](/dotnet/control-panel) — the other end of the link.
- [Commands](/dotnet/commands) — what a PD receives.
- [Events](/dotnet/events) — what a PD reports.
- [API Reference](/dotnet/api) — `PdInfo`, capabilities, channels and errors.
