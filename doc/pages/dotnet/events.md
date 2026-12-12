---
lastUpdated: 2026-12-11
description: "LibOSDP .NET events reference — every event record a peripheral device reports to a control panel (card read, key press, biometrics, status, manufacturer, smart card, TRS, notification) and its fields."
---
# Events

Events travel from a PD to a Control Panel. In .NET each event is a sealed
record deriving from `OsdpEvent`. A PD reports one with
[`PeripheralDevice.SubmitEventAsync`](/dotnet/peripheral-device#reporting-events);
a CP receives it through
[`ControlPanel.EventReceived`](/dotnet/control-panel#events).

Because each event is its own type, a `switch` gives you exactly the right
fields:

```csharp
cp.EventReceived += (_, e) =>
{
    string text = e.Event switch
    {
        CardReadEvent card => $"card {Convert.ToHexString(card.Data)} ({card.Format})",
        KeyPressEvent keys => $"keys {Convert.ToHexString(keys.Data)}",
        StatusEvent status => $"{status.Type} status {Convert.ToHexString(status.Report)}",
        _ => e.Event.ToString(),
    };
    Console.WriteLine($"PD {e.Address}: {text}");
};
```

Fields are validated when a PD submits the event, so a value out of range
throws `ArgumentException` there.

<!-- csdoc:type:OsdpEvent -->

## Card and keypad

### CardRead

A card was presented to a reader. For the raw formats, `Bits` is the exact
bit count and `Data` the packed payload. `CardFormat.Ascii` exists for
completeness, but LibOSDP does not support osdp_FMT, so a PD cannot submit
an ASCII card read:

<!-- csdoc:type:CardReadEvent -->

<!-- csdoc:type:CardFormat -->

### KeyPress

<!-- csdoc:type:KeyPressEvent -->

## Biometrics

A PD's answers to a `BioReadCommand` and a `BioMatchCommand`. A template
larger than one packet is delivered only when both sides set
`OsdpFlags.BioReadrMultipart`; see
[Multi-part Messages](/protocol/multipart#the-special-case-biometric-read-replies).

<!-- csdoc:type:BioReadEvent -->

<!-- csdoc:type:BioMatchEvent -->

<!-- csdoc:type:BioStatus -->

## Smart cards

### PIV

A PD's answers to the PIV commands, carrying the payload reassembled from
the multi-part reply. On the PD, submit one to answer the corresponding
command — from inside the command handler for an inline reply, or later for
delivery on a following poll.

<!-- csdoc:type:PivDataEvent -->

<!-- csdoc:type:GenAuthEvent -->

<!-- csdoc:type:CrAuthEvent -->

### Transparent Reader (TRS)

What a reader reports about a smart card: one arriving
(`TrsCardInfoEvent`), its presence (`TrsCardPresentEvent`), the card's
answer to an APDU (`TrsCardDataEvent`), a PIN entry finishing
(`TrsPinCompleteEvent`), or an exchange the reader could not do
(`TrsErrorEvent`). On the PD, submit these to answer the TRS commands. See
[Transparent Reader Support](/libosdp/smartcard#transparent-reader-support-trs).

<!-- csdoc:type:TrsCardInfoEvent -->

<!-- csdoc:type:TrsCardPresentEvent -->

<!-- csdoc:type:TrsCardDataEvent -->

<!-- csdoc:type:TrsPinCompleteEvent -->

<!-- csdoc:type:TrsErrorEvent -->

<!-- csdoc:type:TrsCardProtocol -->

<!-- csdoc:type:TrsCardStatus -->

<!-- csdoc:type:TrsErrorCode -->

## Status and manufacturer

### Status

A status report from the PD — inputs, outputs, tamper and power, or a
reader's. The CP receives one as the answer to a
[`StatusCommand`](/dotnet/commands#status).

<!-- csdoc:type:StatusEvent -->

### Manufacturer

Vendor-specific replies, status and errors.

<!-- csdoc:type:ManufacturerReplyEvent -->

<!-- csdoc:type:ManufacturerStatusEvent -->

<!-- csdoc:type:ManufacturerErrorEvent -->

## Notification

A library notification, delivered through `EventReceived` when the PD's
`PdInfo.Flags` include `OsdpFlags.EnableNotification`. It is never
submitted. See [Notifications](/dotnet/api#notifications).

<!-- csdoc:type:NotificationEvent -->

## See also

- [Peripheral Device](/dotnet/peripheral-device) — how events are submitted and completed.
- [Commands](/dotnet/commands) — the records a CP sends.
- [API Reference](/dotnet/api) — the remaining enums and supporting types.
