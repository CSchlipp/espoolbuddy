← [Back to README](../README.md)

# API reference

This is mostly useful if you're working on Bambuddy itself, or curious what
actually goes over the wire. The console consumes the Bambuddy API
**unchanged** — no server-side modifications are needed to use ESPoolBuddy.

## Endpoints used

| Method | Endpoint | Purpose |
|---|---|---|
| POST | `/api/v1/spoolbuddy/devices/register` | Register device on boot |
| POST | `/api/v1/spoolbuddy/devices/{id}/heartbeat` | Periodic heartbeat + command polling |
| POST | `/api/v1/spoolbuddy/nfc/tag-scanned` | NFC tag detected event |
| POST | `/api/v1/spoolbuddy/nfc/tag-removed` | NFC tag removed event |
| POST | `/api/v1/spoolbuddy/scale/reading` | Scale weight report |
| POST | `/api/v1/spoolbuddy/nfc/write-result` | Result of NTAG write operation |
| POST | `/api/v1/spoolbuddy/nfc/write-tag` | Ask Bambuddy to queue a tag write for this console (**Write** on the console) |
| POST | `/api/v1/spoolbuddy/devices/{id}/calibration/set-tare` | Update tare offset |
| POST | `/api/v1/spoolbuddy/diagnostics/{id}/result` | Diagnostic run result |
| POST | `/api/v1/spoolbuddy/devices/{id}/system/command-result` | System command acknowledgement |
| GET | `/api/v1/printers/{id}/status` | Printer/AMS state; `awaiting_plate_clear` drives the plate-clear popup |
| GET | `/api/v1/settings/ui-preferences` | Read `require_plate_clear` (the popup only shows when Bambuddy requires plate-clear confirmation) and `time_format` (header clock format) |
| POST | `/api/v1/printers/{id}/clear-plate` | Confirm the build plate is clear (popup **Confirm**) |
| GET | `/api/v1/spoolman/status` | Which inventory Bambuddy uses (Spoolman or its own database) |

## Tag data sent with a scan

`POST /nfc/tag-scanned` carries the tag's bytes as well as its UID, so
Bambuddy can decode the tag itself
([bambuddy#2685](https://github.com/maziggy/bambuddy/issues/2685) for Bambu
tags, [#3657](https://github.com/maziggy/bambuddy/issues/3657) for NTAGs):

| Field | What it holds |
|---|---|
| `ndef_hex` | An NTAG's data area from page 4 to the end of its NDEF message, as hex (at most 888 bytes, an NTAG216) |
| `raw_blocks` | A Bambu tag's blocks, `{"<block>":"<32 hex>",...}` |

For a tag no spool owns, a Bambuddy release after 1.3.2 answers with
`tag_data` (its Quick Add prefill) and `tag_format` (`bambu`, `opentag3d`,
`openspool`, `filaman_system`, `filaman`, `filaman_mfr` or `blank`). The
console shows that prefill on the unlinked-tag panel and creates the spool
from it on **Add to Inventory**. Fields it leaves empty keep the console's
own decode. An older Bambuddy ignores both fields. If Bambuddy refuses the
request with a 4xx, the console sends the scan again without them, so the
spool is still found.

A scale passes the same fields on in its push to the console, which sends
them to Bambuddy as if it had read the tag. To stay under the 2 KB a console
from before this change accepts, a scale leaves `ndef_hex` out when the push
would grow past that.

## Inventory endpoints (internal vs. Spoolman)

The console asks Bambuddy which inventory it uses with `GET /spoolman/status`:
Spoolman when `enabled` is true and a `url` is set, otherwise Bambuddy's own
database. It checks once after registering and again every 5 minutes, so
switching in Bambuddy's settings needs no reflash. In Spoolman mode the console
still only talks to Bambuddy — Bambuddy proxies to Spoolman. All paths are under
`/api/v1`.

| Purpose | `internal` | `spoolman` |
|---|---|---|
| Get one spool | `GET /inventory/spools/{id}` | `GET /spoolman/inventory/spools/{id}` |
| List spools (NFC picker, where spools that already have a tag are skipped, and Storage tab) | `GET /inventory/spools` | `GET /spoolman/inventory/spools` |
| Link a tag to a spool | `PATCH /inventory/spools/{id}/link-tag` `{tag_uid, tray_uuid, tag_type, data_origin}` | `PATCH /spoolman/inventory/spools/{id}/tag` `{tag_uid, tray_uuid}` — `tray_uuid` is left out when empty (it must be 32 hex characters) |
| Unlink a tag | same endpoint, empty values | `PATCH /spoolman/inventory/spools/{id}` `{"tag_uid": null}` |
| Create a spool from a tag | `POST /inventory/spools` (tag in the body) | `POST /spoolman/inventory/spools`, then `PATCH …/{id}/tag` |
| Set / clear a spool's location | `PATCH /inventory/spools/{id}` `{"location_id": N \| null}` | `PATCH /spoolman/inventory/spools/{id}` (same body) |
| Archive a spool | `POST /inventory/spools/{id}/archive` | `POST /spoolman/inventory/spools/{id}/archive` |
| List slot assignments | `GET /inventory/assignments?printer_id=` (spool data is nested) | `GET /spoolman/inventory/slot-assignments/all?printer_id=` (ids only), plus one `GET /spoolman/inventory/spools/{id}` per assigned spool for weight, brand and colour |
| Assign a spool to a slot | `POST /inventory/assignments` `{spool_id, …}` | `POST /spoolman/inventory/slot-assignments` `{spoolman_spool_id, …}` |
| Unassign a slot | `DELETE /inventory/assignments/{printer}/{ams}/{tray}` | `DELETE /spoolman/inventory/slot-assignments/{spool_id}` |
| Storage locations: list, link/unlink a tag (`identifier`) | `GET` / `PATCH /inventory/locations[/{id}]` | same (Bambuddy keeps the catalog itself) |
| "Does a spool already own this tag?" (before linking a location) | `GET /inventory/spools/by-tag?tag_uid=` | scan of `GET /spoolman/inventory/spools` for a matching `tag_uid` or `tray_uuid` |
| Update spool weight | `POST /spoolbuddy/scale/update-spool-weight` (Bambuddy picks the backend) | same |

Spoolman-mode limits, all on Bambuddy's side: a spool created from a Bambu or OpenTag3D tag
gets no hotend temperatures, `tag_type` or `data_origin`, and the empty-spool
weight is not stored on the spool.

## Backend commands handled

Commands received in the `pending_command` field of the heartbeat response:

| Command | Action |
|---|---|
| `tare` | Zero the scale and report the new tare offset |
| `write_tag` | Write NDEF data to the next NTAG presented (see below) |
| `run_nfc_diag` / `run_scale_diag` / `run_read_tag_diag` | Return a mocked diagnostic result (no external scripts on ESP32) |
| `apply_system_config` | Update `backend_url` / `api_key` in RAM (reboot to persist) |
| `reboot` / `shutdown` / `restart_daemon` | `ESP.restart()` |
| `restart_browser` | No-op (no browser on ESP32) |

## Tag writes

Bambuddy builds the NDEF data (OpenTag3D) and repeats `write_tag` in every
heartbeat until the device reports to `/nfc/write-result`. A write started on
the console goes through Bambuddy too: **Write** posts `/nfc/write-tag` for this
device and sends a heartbeat straight away to fetch the command. **Cancel** in
the write popup ends a write still waiting for a tag as a failed write
("Cancelled on the console"), which clears it in Bambuddy.

- The write goes to the next NTAG presented, or to one already on the reader.
- `ndef_data_hex` is OpenTag3D v1. Bambuddy since maziggy/bambuddy#3500 also
  sends `ndef_v2_hex` (OpenTag3D 2.004), which is written instead when the tag
  has room for it (NTAG215/216). Capacity comes from the tag's own CC in page 3.
  A blank NTAG213/215/216 is formatted first.
- Older Bambuddy releases start the data with a copy of the Capability
  Container. The device removes it and writes the NDEF message from page 4.
- The result message says which went on: "Write successful (OpenTag3D v2)".
- An `ndef_v2_hex` that isn't a complete NDEF message is ignored, with a
  warning in the log, and v1 is written.
- A write request without a usable `ndef_v2_hex` tells the console that
  Bambuddy doesn't send v2, and one with it that it does. The console keeps this, and
  marks v1 tags "Older format" only while Bambuddy sends v2.
- Page 4 is written last, and the data is read back and compared.
- A tag that is too small, write-protected or not an NTAG fails with a message
  that Bambuddy shows on its write page.
- Each request goes to the reader of the console or of the scale, depending on
  where the last tag was seen. All its repeats go to the same reader.
- Once `write_tag` is no longer in the heartbeat (cancelled in Bambuddy, or
  replaced by another command), a write still waiting for a tag is dropped. A
  write sent to the scale is cancelled there too.
- Repeats that arrive while a result is on its way to Bambuddy are ignored.
  A result is not sent once Bambuddy has stopped waiting for it. If Bambuddy
  doesn't answer at all, the result is sent up to 3 times.
- A write that sees no tag within 60 s fails with `tag_uid` `00000000`.
- Tags written by SpoolBuddy before #3500, which have the Capability Container
  at the start of page 4, are still read, and marked "Needs rewrite".
- The console forwards `ndef_v2_hex` to the scale with the write. A scale
  without this support ignores it and writes v1.

## SSH key deployment

The Bambuddy backend may send an SSH public key in registration/heartbeat
responses — on a Raspberry Pi SpoolBuddy this is written to
`~/.ssh/authorized_keys`. **ESPHome devices cannot accept SSH connections**,
so this component ignores the key. The Pi daemon doesn't report deploying it
either, so Bambuddy expects no reply.
