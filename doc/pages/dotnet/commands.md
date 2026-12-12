---
lastUpdated: 2026-12-11
description: "LibOSDP .NET commands reference — every command record a control panel sends to a PD (output, LED, buzzer, text, keyset, comset, manufacturer, file transfer, status, smart card, TRS, biometrics) and its fields."
---
# Commands

Commands travel from a Control Panel to a PD. In .NET each command is a
sealed record deriving from `OsdpCommand`. You construct one and hand it to
[`ControlPanel.SubmitCommandAsync`](/dotnet/control-panel#command-completion);
a PD receives the same record in its
[command handler](/dotnet/peripheral-device#the-command-handler):

```csharp
await cp.SubmitCommandAsync(101, new BuzzerCommand(
    Reader: 0,
    ControlCode: BuzzerControlCode.DefaultTone,
    OnCount: 10,
    OffCount: 10,
    RepCount: 3));
```

Fields are validated when the command is submitted: an out-of-range value or
an over-long buffer throws `ArgumentException` at the submitting line rather
than being truncated on its way into a packet. The maximum lengths are given
with each field below.

<!-- csdoc:type:OsdpCommand -->

## Reader output

### Output

Drive a digital output line:

<!-- csdoc:type:OutputCommand -->

<!-- csdoc:type:OutputControlCode -->

### LED

Control a reader LED. An LED command carries a **temporary** block, a
**permanent** block, or both; a block left `null` leaves that state
unchanged. Counts are in units of 100 ms.

<!-- csdoc:type:LedCommand -->

<!-- csdoc:type:TemporaryLedParams -->

<!-- csdoc:type:PermanentLedParams -->

<!-- csdoc:type:TemporaryLedControlCode -->

<!-- csdoc:type:PermanentLedControlCode -->

<!-- csdoc:type:LedColor -->

### Buzzer

<!-- csdoc:type:BuzzerCommand -->

<!-- csdoc:type:BuzzerControlCode -->

### Text

<!-- csdoc:type:TextCommand -->

<!-- csdoc:type:TextControlCode -->

## Configuration

### Comset / ComsetDone

Change a PD's address and baud rate. The CP submits a `ComsetCommand`; the
PD's command handler receives it, and the library replies with the new
settings. Once that reply has gone out and the change has taken effect, the
library hands the PD's command handler a `ComsetDoneCommand`. Applications
never submit a `ComsetDoneCommand`.

<!-- csdoc:type:ComsetCommand -->

<!-- csdoc:type:ComsetDoneCommand -->

### TdSet

Set the PD's clock. The PD must advertise `Capability.TimeKeeping`.

<!-- csdoc:type:TdSetCommand -->

### Keyset

Set a new Secure Channel Base Key on a PD, over an active secure channel. The
command completes once a session has settled the key. See
[Secure Channel](/libosdp/secure-channel) for how keying and install mode
work.

<!-- csdoc:type:KeysetCommand -->

## Data and status

### Manufacturer

Send a vendor-specific payload. The PD answers it with a
`ManufacturerReplyEvent`.

<!-- csdoc:type:ManufacturerCommand -->

### File Transfer

Send a file to the PD. Both sides register an
[`IFileOperations`](/dotnet/api#file-transfer) first, and the command
completes when the transfer ends. To abort one in progress, call
`ControlPanel.Cancel(address, MpMsgType.FileTransfer)`.

<!-- csdoc:type:FileTransferCommand -->

### Status

Ask the PD for a status report. A PD answers it from its command handler with
`CommandReply.WithAnswer`, filling in `Report`; the CP receives the report as
a `StatusEvent`.

<!-- csdoc:type:StatusCommand -->

<!-- csdoc:type:StatusReportType -->

### Notification

A library notification delivered to the PD's command handler when its
`PdInfo.Flags` include `OsdpFlags.EnableNotification`. It is never
submitted. See [Notifications](/dotnet/api#notifications).

<!-- csdoc:type:NotificationCommand -->

## Smart cards

### PIV

Talk to a PIV card attached to the PD. `PivDataCommand` retrieves a data
object; `GenAuthCommand` and `CrAuthCommand` run a cryptographic challenge
against the card. The payloads travel as multi-part messages, and the PD
answers with the matching `PivDataEvent`, `GenAuthEvent` or `CrAuthEvent`. See
[Smartcard Commands](/libosdp/smartcard).

<!-- csdoc:type:PivDataCommand -->

<!-- csdoc:type:GenAuthCommand -->

<!-- csdoc:type:CrAuthCommand -->

### Transparent Reader (TRS)

Drive a smart card directly: a `TrsStartCommand` opens a card session,
`TrsSendApduCommand`, `TrsEnterPinCommand` and `TrsCardScanCommand` work
inside it, and a `TrsStopCommand` closes it. See
[Smart cards (TRS)](/dotnet/control-panel#smart-cards-trs) and
[Transparent Reader Support](/libosdp/smartcard#transparent-reader-support-trs).

<!-- csdoc:type:TrsStartCommand -->

<!-- csdoc:type:TrsSendApduCommand -->

<!-- csdoc:type:TrsEnterPinCommand -->

<!-- csdoc:type:TrsPinBlock -->

<!-- csdoc:type:TrsPinLengthField -->

<!-- csdoc:type:TrsPinFormat -->

<!-- csdoc:type:TrsPinComplete -->

<!-- csdoc:type:TrsCardScanCommand -->

<!-- csdoc:type:TrsStopCommand -->

## Biometrics

### BioRead / BioMatch

Ask a reader to capture a biometric (`BioReadCommand`) or match one against a
supplied template (`BioMatchCommand`). The PD answers with a `BioReadEvent`
or `BioMatchEvent`. A captured template larger than one packet is only
carried when both sides set `OsdpFlags.BioReadrMultipart`; see
[multi-part biometric replies](/protocol/multipart#the-special-case-biometric-read-replies).

<!-- csdoc:type:BioReadCommand -->

<!-- csdoc:type:BioMatchCommand -->

<!-- csdoc:type:BioType -->

<!-- csdoc:type:BioFormat -->

## See also

- [Control Panel](/dotnet/control-panel) — how commands are submitted and completed.
- [Events](/dotnet/events) — the records a PD sends back.
- [API Reference](/dotnet/api) — the remaining enums and supporting types.
