# Portal wire protocol

The commands and frame layout the game and a Portal of Power exchange. `PortalDevice`,
`SoftwarePortal` and `UsbPortal` implement this protocol; see [figures.md](figures.md) for the
figure file format.

## Frames

Every frame, in both directions, is 32 bytes. On the Xbox 360 side it is the `0B 14` header plus a
30-byte payload (`src/portal/xbox_frame.h`). On the raw `PortalDevice` side, and in the real Wii U
portal's USB reports, it is the 32-byte payload with no header. The payload's first byte is the
command letter; unused bytes are zero.

## Commands

| Command | Payload | Meaning | Reply |
|---|---|---|---|
| `R` | `52` | ready poll, sent about every 300 ms until answered | `52 02 1B` |
| `A` | `41 <n>` | activate (`n=1`) or deactivate (`n=0`) | `41 <n> FF 77` |
| `S` | `53` | status poll | status frame, see below |
| `C` | `43 R G B` | set LED colour | none |
| `Q` | `51 <slot in low nibble> <block>` | read one 16-byte block of a figure | command byte + 16 data bytes |
| `W` | `57 <slot in low nibble> <block> <16 bytes>` | write one 16-byte block | none |

## Status frames

A read with no queued command reply returns a status frame instead of repeating the last reply:

```
0B 14 53 <4-byte little-endian slot states> <counter> <active>
```

Slot states are 2 bits per slot, slot 0 lowest: `0` empty, `1` present, `2` removing, `3` added.
The counter goes up by one on every status frame; the active flag is 1 after an `A 01`. The game
polls the read side continuously (tens of times a second), whether or not a portal answers.

## Figure validation

The game reads and writes a figure as its 64 16-byte blocks over `Q` and `W`, and validates the
data. An all-zero or otherwise invalid figure is accepted onto the portal but shown in-game as "A
toy on the Portal of Power has a problem." A figure with a correct block-0 checksum and a valid
id/variant at their fixed offsets is accepted and played normally, including progress writes back
to block 8 and others during play.
