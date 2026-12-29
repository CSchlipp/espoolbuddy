← [Back to README](../README.md)

# Using the device

Screenshots are from the 480×320 WT32-SC01 Plus console with demo data. The
Panda Touch shows the same screens at 800×480. The
[Lite console](console-lite.md#using-it) has its own single-screen UI; its
page shows the same situations, with the same demo data, on the Lite.
Scanning, auto-assign, Quick Weight, the archive and build-plate prompts,
storage-location tags and sleep all work the same way there. Its page walks
through every screen.

- **Scan a tag**: hold an NFC tag (Bambu Lab spool tag, or your own NTAG
  213/215/216) near the console's or scale's PN532 antenna. The console
  jumps to the NFC tab automatically on a new scan; with no tag on the reader
  that tab shows *Place spool tag on reader*.

  <img src="images/ui/full/nfc-waiting.png" alt="NFC tab waiting for a tag: NFC icon and Place spool tag on reader" width="360">
  <img src="images/ui/full/nfc-spool.png" alt="NFC tab showing a scanned spool: name, colour, remaining weight, the tag chip in the top-left corner, and Quick Weight / Print Label / Done buttons" width="360">

- **Scan + load auto-assigns the AMS slot**: after scanning a tag linked to
  a known spool, loading that physical spool into any AMS slot within the
  next 60 s automatically assigns the spool to that slot in Bambuddy and
  configures it — no manual assignment step needed. The countdown runs in the
  top-right corner, and a green **Assigned:** banner names the slot once it's
  done. If nothing is loaded in time, the header shows *Timed out — rescan to
  assign*.

  <img src="images/ui/full/assigned.png" alt="Spool view with the green banner Assigned: AMS-A · Slot 4" width="360">
  <img src="images/ui/full/timeout.png" alt="NFC tab back to Place spool tag on reader, with Timed out — rescan to assign in the header" width="360">

  With a Bambuddy that has the pending load (bambuddy#3756), Bambuddy picks
  the slot instead of the console. It waits for the slot to finish loading
  (up to 30 s), so the banner shows *Loading into AMS-A · Slot 4...* in place
  of the countdown meanwhile. It leaves a spool with a Bambu RFID tag to the
  tag, moves the spool out of any slot it was assigned to before, and assigns
  nothing when two slots are loaded at once or when the slot already has a
  spool on a printer that is printing. When nothing was assigned, an amber
  banner beside **Done** says why for 8 s; assign the spool on the AMS tab
  instead. If the printer was off, the spool is still assigned and the
  banner says the slot's settings go out when the printer is back. An older
  Bambuddy keeps the console's own matching described above.

  <img src="images/ui/full/assign-loading.png" alt="Spool view with a teal banner Loading into AMS-A · Slot 4... beside Done" width="360">
  <img src="images/ui/full/assign-failed.png" alt="Spool view with an amber banner Two slots loaded, Assign it on the AMS tab, beside Done" width="360">
  <img src="images/ui/full/assign-offline.png" alt="Spool view with an amber banner Assigned: AMS-A · Slot 4, Printer offline: sent when it's back" width="360">

- **Removing a spool from the AMS behaves like scanning it**: when a known,
  already-loaded spool is taken out of an AMS slot, ESPoolBuddy treats that
  exactly like the tag being scanned again (same chime, same jump to the NFC
  tab). You can immediately load it into the same or a different slot and
  that slot gets assigned/configured automatically, same as a fresh scan.
  If the spool has a storage location, the badge beside it says **Goes back
  to**. That needs **Clear Location on AMS Load** turned off (see **Storage
  locations** below), or the location is cleared when the spool is loaded.
  When you pull several spools, the console holds the one pulled last; it
  checks every 5 s while it holds one. Spools pulled within the same few
  seconds can't be told apart, so then it holds none and the header asks you
  to scan the one you load.

  <img src="images/ui/full/ams-removed.png" alt="Spool view of a Bambu Lab PLA Matte Charcoal spool #42 just taken out of the AMS, with Goes back to Garage / Shelf 2 beside the spool" width="360">

- **Storage locations**: assign a spool to a shelf, drawer or box from
  Bambuddy's list, on screen or with an NFC tag on the location itself.
  Locations are created and renamed in Bambuddy.
  - **On screen**: a scanned spool shows its location as a purple badge next to
    its icon, or a faint **Set location** badge if it has none. Tap the badge
    to pick a location from a list, or **None** to clear it.
  - **With a tag**: scan a linked location tag while a spool is staged (freshly
    scanned, or just removed from an AMS slot) to assign the spool to that
    location. With nothing staged, the tag shows what is stored there (see
    **Storage tab** below).
  - **Linking a tag**: open the location on the **Storage tab**, tap the tag
    icon at the top right, then present the tag. The icon turns teal. Tap it
    again to unlink the tag. You can also start from the tag: scan a new one,
    tap **Link to Location** on the unlinked-tag panel and pick the location.
    That is offered when Bambuddy has locations and the tag carries no filament
    data, and it asks before replacing a location's tag.
  - **One tag, one use**: a tag already linked to another location or to a
    spool is refused, with a message naming what it's linked to. Unlink it
    there first.
  - **Levels**: from Bambuddy 1.4.2, a location can be inside another one (a
    shelf in a rack, a rack in a room). ESPoolBuddy shows its full path,
    `Garage / Rack 1 / Shelf 2`, and groups the locations by it on the Storage
    tab. With any version you can also write the levels in the name, with ` / `
    or ` - ` between them. A name too long for the badge drops its leading
    levels.
  - **Clear Location on AMS Load** (Settings → Features): by default, loading a
    spool into an AMS slot clears its storage location, which Bambuddy itself
    does not do. Turn it off to leave the location as it is. The setting only
    appears when Bambuddy has at least one storage location.
  - **With Spoolman**: the location list comes from Bambuddy's own catalog,
    which it fills from the locations on your Spoolman spools when it refreshes
    its spool list (at most about once a minute), so a location you only just
    typed into Spoolman can take a moment to show up. A spool that was loaded
    into an AMS under Bambuddy before 1.2.5.4 may still carry an old location
    like `H2D-1 - AMS A1` in Spoolman, and the badge shows it as-is.

  Linking a tag to a location is an ESPoolBuddy feature: the tag is kept in
  the location's `identifier` field in Bambuddy, which Bambuddy itself does
  not use yet.

  <img src="images/ui/full/location.png" alt="Spool view with a purple Shelf A badge and Assigned to Shelf A in the header" width="360">
  <img src="images/ui/full/location-picker.png" alt="Storage Location list for spool #39, scrolled down: each location with its spool count, Shelf A outlined as the current one" width="360">
  <img src="images/ui/full/location-link.png" alt="Link Tag to Location list for a new tag, scrolled down: each location, with Has a tag next to Shelf A" width="360">
  <img src="images/ui/full/storage-link.png" alt="Waiting for tag popup over a location on the Storage tab: Present the tag to link it to Garage / Shelf 1" width="360">

- **Storage tab**: see what is stored where. The tab is only shown when
  Bambuddy has a storage location. It lists the locations with their spool
  counts, then **No location** for the spools without one. Tap a location to
  see its spools, and its name at the top or the tab to return to the list.
  - **Groups**: locations inside the same one, and names that share a first
    part (`Garage / Shelf 1` and `Garage / Shelf 2`, or `Garage - Shelf 1` and
    `Garage - Shelf 2`), are grouped below an **(all)** row. It shows
    the spools of the whole group in one list, with each spool's location
    below its brand. The spaces around the `/` or `-` matter: `Garage-1` is a
    plain name.
  - **Spools**: each row has the color, material, brand, ID and how much is
    left. A loaded spool instead says which AMS and slot it is in, and which
    printer if you have more than one. Tap a row to **Move** the spool to
    another location or, with a label printer, to **Print Label**.
  - **Tags**: a small tag icon marks the locations that have an NFC tag. Scan
    one while no spool is staged to go straight to its location.
  - **Updates**: the list is read again when Bambuddy's spool count for the
    location changes, and every 5 minutes; if that fails, the old list stays
    and the header shows its age. Bambuddy before 1.4.2 can only send the
    whole inventory, so with a lot of spools a list takes a moment to load
    there. It shows up to 90 spools and says how many more there are.

  <img src="images/ui/full/storage.png" alt="Storage list: Shelf A, Dry Box and Drawer 3 with their spool counts, then Garage (all) with its shelves indented below it" width="360">
  <img src="images/ui/full/storage-spools.png" alt="Shelf A, 4 spools, with a teal tag icon at the top right: a row for each with color, material, brand, ID and a bar for the filament left; the last one instead says which printer and AMS slot it is in" width="360">
  <img src="images/ui/full/storage-group.png" alt="Garage, 5 spools: the same rows, with Shelf 1, Shelf 2 or Shelf 3 below each brand" width="360">
  <img src="images/ui/full/storage-spool.png" alt="Popup for spool #31, Polymaker PETG Forest Green, 370 of 1000 g, Shelf A, with Move, Print Label and Close" width="360">

- **Home location**: for a console that belongs to a shelf, rack or room.
  Open the location, or an **(all)** group, on the Storage tab and tap the
  house at the top right; it turns solid. Tap it again to have no home. Each
  console has its own home, kept across restarts.
  - **Going back**: after a minute without use the console returns to its
    home, unless a spool or a dialog is open. Dimming and sleep work as before.
  - **Store here**: the NFC tab offers this for a spool that is stored
    somewhere else. It moves the spool to the home location or, if home is a
    group, asks which of its locations.

  <img src="images/ui/full/storage-home.png" alt="Garage / Shelf 1 with a solid house at the top right: it is this console's home" width="360">
  <img src="images/ui/full/nfc-store-here.png" alt="Scanned spool with a purple Store here button between Print Label and Done" width="360">

- **Unknown tag → create a spool entry**: scanning a tag with no matching
  spool in Bambuddy opens the unlinked-tag panel with an **Add to
  Inventory** button. For a Bambu Lab tag the new spool is populated from
  the tag itself — material and subtype, colour name and RGBA, brand,
  label weight, slicer filament id and hotend temperatures. An
  [OpenTag3D](https://opentag3d.info) tag is decoded the same way —
  material and modifier, manufacturer, colour name and RGBA, label and
  empty-spool weight and hotend temperatures. For any other tag (plain NTAG,
  foreign spool, or a tag that could not be decoded) it falls back to a
  default entry (PLA, 1000 g). Either way the spool is linked to
  that tag and carries a `"Created by ESPoolBuddy"` note so it's easy to
  identify later. With the Spoolman backend everything above is still filled
  in except the hotend temperatures, which Bambuddy does not accept for
  Spoolman spools. This works the same whether the tag was scanned on the
  console or on the scale — the scale decodes the tag itself and pushes the
  decoded values to the console along with the UID. Once it's created, the
  new spool is shown just like a scanned one: its details, the 60 s window to
  load it into an AMS slot, and **Quick Weight**.

  With a Bambuddy release after 1.3.2, the console also sends the tag's
  bytes with the scan (an NTAG's NDEF data, a Bambu tag's blocks) and
  Bambuddy decodes them as well
  ([bambuddy#3657](https://github.com/maziggy/bambuddy/issues/3657)). Its
  decode is matched against Bambuddy's catalogue (colour names, slicer
  profile, empty-spool weight) and takes over where it has a value. It also
  reads formats the firmware doesn't: [OpenSpool](https://openspool.io)
  and [FilaMan](https://github.com/ManuelW77/Filaman) tags, which then get
  their own titles and an **Add to Inventory** filled from them. A FilaMan
  tag whose spool is already in Spoolman is left as a plain tag, so it isn't
  added twice. An older Bambuddy ignores the extra data, and the console's
  own decode stays.

  The panel already previews what will be added: the title names the tag
  type ("New Bambu Lab Tag discovered", "New OpenTag3D discovered", "New
  OpenSpool tag discovered", "New FilaMan tag discovered" or "New generic NFC
  Tag discovered"), the spool icon is tinted in the tag's colour, and the line
  below the title shows the material, colour name and spool weight decoded
  from the tag (plus the brand for every tag but Bambu Lab's). Tags without
  decodable filament data show a grey spool and "No filament info on tag".
  A Bambu Lab tag the reader can't read straight away (a spool still being
  set down) is read again for up to 3 s before the panel appears. If it
  still shows "No filament info on tag", lift the spool and set it down
  again rather than adding it.

  <img src="images/ui/full/nfc-unlinked.png" alt="NFC tab for an unlinked NTAG: grey spool icon, New generic NFC Tag discovered, No filament info on tag and its UID, with Add to Inventory, Assign Spool and Discard buttons" width="360">
  <img src="images/ui/full/nfc-unlinked-bambu.png" alt="NFC tab for an unlinked Bambu Lab tag: spool icon tinted in the tag colour, New Bambu Lab Tag discovered, with material, colour name and weight decoded from the tag above its UID" width="360">
  <img src="images/ui/full/nfc-unlinked-opentag3d.png" alt="NFC tab for an unlinked OpenTag3D tag: spool icon tinted in the tag colour, New OpenTag3D discovered, with manufacturer, material, colour name and weight decoded from the tag above its UID" width="360">
  <img src="images/ui/full/nfc-unlinked-openspool.png" alt="NFC tab for an unlinked OpenSpool tag as Bambuddy decoded it: spool icon tinted orange, New OpenSpool tag discovered, Polymaker PLA · Orange · 1000 g above its UID" width="360">

  After **Add to Inventory** the new spool is shown like a scanned one, with
  *Created spool #N* in the header:

  <img src="images/ui/full/created.png" alt="Spool view of the new Bambu Lab PLA Matte Desert Tan spool #43, with Created spool #43 in the header" width="360">

- **Unknown tag → link to an existing spool**: from that same panel, use
  **Assign Spool** instead to link the tag to an existing, untagged spool.
  The picker shows your 9 most recently added spools in a grid for quick
  selection, but you're not limited to those: **Enter spool ID** opens a
  keypad for any spool ID. Below the number it names the spool that ID
  belongs to, so a typo shows before you tap **Link**.

  <img src="images/ui/full/nfc-picker.png" alt="Spool picker: a grid of the 9 most recent spools and an Enter spool ID button" width="360">

- **Weigh a spool**: place it on the scale — the weight and a "stable"
  indicator show on the console once the reading settles (~750 ms after it
  stops changing). While it is still moving it reads *Settling*; with no
  scale reporting it reads *No scale connected*.

  <img src="images/ui/full/scale.png" alt="Scale tab: current weight, stable indicator, Tare and Calibrate buttons" width="360">
  <img src="images/ui/full/scale-settling.png" alt="Scale tab: 1019.8 g, Settling" width="360">
  <img src="images/ui/full/scale-no-scale.png" alt="Scale tab: No scale connected" width="360">

  **Calibrate** asks for a known weight on the empty scale: type its weight
  in grams on the keypad (it starts at the last one used) and tap
  **Calibrate**.

  <img src="images/ui/full/calibrate.png" alt="Calibrate scale keypad: 100 g entered, a 10-key pad with backspace, Cancel and Calibrate" width="360">

- **Quick Weight**: with a spool shown and the scale stable, the **Quick
  Weight** button shows the filament and total weight (e.g. *773g (1023g)*);
  one tap records it in Bambuddy (*Weight saved*). If the reading isn't stable
  yet, the **Update Spool Weight** popup shows it live and **Update** records
  it. When the weight says the spool is empty, the console offers to archive
  it (**Archive** / **Keep**).

  <img src="images/ui/full/quick-weight.png" alt="Spool view: Quick Weight button reading 773g (1023g) and Weight saved in the header" width="360">
  <img src="images/ui/full/weight-popup.png" alt="Update Spool Weight popup: PLA · Gold, current scale reading 1020 g, Update and Cancel" width="360">
  <img src="images/ui/full/archive.png" alt="Spool Empty popup: PLA Matte · Bambu Lab, Archive this spool?, Archive and Keep" width="360">

- **Tag chip and tag menu**: the top-left corner of the spool view shows
  the tag's format. For a tag carrying [OpenTag3D](https://opentag3d.info)
  data it also says how that data compares with the spool in Bambuddy
  (material, brand and colour): *Matches spool* in green or *Differs* in red.
  Two more say the data is right but a rewrite would improve the tag:
  - *Older format* (blue): OpenTag3D v1 on an NTAG215 or NTAG216, once
    Bambuddy has sent the newer v2 with a write.
  - *Needs rewrite* (amber): written by Bambuddy before it fixed its layout.
    The console reads such tags, but phones and other readers see them as
    empty.

  A **›** next to it means it opens the tag menu:
  - **Write spool to tag**, for an NTAG linked to the spool, writes the spool
    to an NTAG213, NTAG215 or NTAG216 as an OpenTag3D record, which other
    readers (phones, printers) can read without Bambuddy. It reads *Overwrite
    tag with spool* for a tag holding other NDEF data (a URL, another app's
    record), and asks before writing over it; this works for a tag on the
    scale too, with scale firmware from this version on. *Rewrite tag with
    spool* when the data differs or needs a rewrite, and *Update tag to newer
    format* for an older format. With a Bambuddy that sends it, an NTAG215 or
    NTAG216 gets OpenTag3D v2, and an NTAG213 keeps v1, as v2 doesn't fit. The
    tag need not be on the reader yet: a popup asks for it, follows the write
    and tells you when it's done or why it failed. **Cancel** stops a write
    still waiting for a tag; after 60 s without one it gives up by itself.
  - **Unlink** removes the tag from the spool after a confirmation; the tag
    then shows as unlinked when scanned again. For an NTAG on the console's
    reader that holds data (an OpenTag3D record, say), the confirmation also
    offers **Unlink + Erase**: once the unlink has gone through, the tag's
    NDEF message is emptied, so it can be reused for another spool. Keep the
    tag on the reader until the popup says *Tag erased*.

  The console never asks to write a tag by itself, so nothing changes for
  tags that are never written. The write popup also shows for writes started
  from Bambuddy's SpoolBuddy **Write** page (`/spoolbuddy/write-tag`).
  Whatever is on the tag is overwritten; Bambu Lab tags are never written.

  <img src="images/ui/full/tag-menu.png" alt="Tag menu for tag 04C0FFEE000001, spool #36 PLA Bone White: Write spool to tag, Unlink and Cancel" width="360">
  <img src="images/ui/full/tag-write-waiting.png" alt="Popup Write spool #36: Place the tag on the console's reader (60 s), with a Cancel button" width="360">
  <img src="images/ui/full/tag-write-done.png" alt="Popup Tag written: Spool #36 is on the tag, with an OK button" width="360">
  <img src="images/ui/full/tag-chip.png" alt="Spool view of eSUN PLA Plus Bone White with a green Matches spool chip in the top-left corner" width="360">
  <img src="images/ui/full/unlink-confirm.png" alt="Are you sure? Unlink this tag from its spool? with Cancel and Unlink" width="360">

- **Done** clears the spool from the screen. The spool stays in the inventory.
- **AMS / printer status**: the console's AMS tab shows live slot/filament
  state polled from Bambuddy, along with each AMS unit's temperature,
  humidity, and its custom name if one was set in Bambuddy (falls back to a
  default label otherwise). The unit's icon, name, temperature and humidity turn
  orange while it is running a drying cycle. The currently selected
  printer's name also
  shows in the header next to the clock; it only scrolls if the text is too
  long to fit, otherwise it just sits centered. Tap a slot to see its
  spool's details (brand, material, colour, temperatures, remaining weight)
  and to clear its assignment; tapping an empty slot opens the same spool-ID
  keypad to assign a spool to it.

  <img src="images/ui/full/ams.png" alt="AMS tab: AMS units with spool colours, material, spool IDs, remaining-filament bars, temperature and humidity" width="360">
  <img src="images/ui/full/ams-slot.png" alt="AMS slot detail: spool brand and material, colour, temperature range, AMS and slot, weight bar, and Print Label and Clear Assignment buttons" width="360">
  <img src="images/ui/full/spool-keypad.png" alt="Spool-ID keypad for Drawer slot 4: 37 typed, matching TPU 95A, Bambu Lab, Orange, with a 10-key pad, backspace and Assign" width="360">

- **Swipe between AMS pages**: on the AMS tab, swipe left for the next page and
  right for the previous one — the same thing the prev/next buttons do, and
  equally limited to the pages that actually exist.
- **AMS rows per screen**: Settings → Features → **Rows/Page** controls how
  many AMS rows are shown at once (1/2/3 on the WT32-SC01 Plus console,
  1/2/3/5 on Panda Touch). Fewer rows per page means each row — and its
  icons and text — grows to fill the freed space instead of leaving it
  blank; more AMS units than fit on one page are reached via the existing
  prev/next buttons. Defaults to the max for your console, which looks the
  same as before this setting existed.

  <img src="images/ui/full/settings-features.png" alt="Settings → Features: Rows/Page and Clear Location on AMS Load toggles" width="360">

- **Plate-clear popup**: when Bambuddy's queue is waiting for you to confirm
  the build plate is empty after a print, the console shows a full-screen
  **Build Plate Clear** popup (and wakes the screen) with **Confirm** and
  **Discard** buttons — Confirm does the same as Bambuddy's "Clear Plate"
  button. It follows Bambuddy's **Require plate-clear confirmation** setting
  (Settings → Workflow → Queue & Dispatch, off by default): on in Bambuddy 
  shows the popup after every print, off never shows it. The setting is 
  unrelated to Bambuddy's camera-based plate detection. The console re-reads
  it every poll interval, so a change in Bambuddy takes effect within one 
  poll interval (30 s by default).

  <img src="images/ui/full/plate-clear.png" alt="Build Plate Clear popup: Please confirm that the build plate has been cleared, with Discard and Confirm" width="360">

- **Header clock format**: follows Bambuddy's **Time format** setting.
  **12h** shows `2:05 PM`; **24h** and **System** both show `14:05`, since
  the console has no system locale to follow. Like the plate-clear setting,
  it's re-read every poll interval.
- **Quick settings**: swipe down from anywhere on the console to pull open a
  quick-settings drawer, and swipe up, tap its chevron handle, or tap the
  dimmed area behind it to close it again. It holds up to three tiles:
  **Power** — only shown when there is a smart plug to act on: one assigned
  to the selected printer, or one not assigned to any printer. If the
  selected printer has a plug with "Controls printer power" enabled in
  Bambuddy, tap to toggle it on/off (icon lights up green while on) and hold
  to open a popup listing every relevant plug (the printer's own, plus any
  not assigned to a printer) so you can flip each individually. If there is
  no such power plug, tapping opens that popup directly. The popup stays
  open after a toggle so you can switch several in a row, and only closes
  via its **Close** button — **Printer** — tap to
  switch to the next printer, hold to open the full printer picker; the icon
  is green while that printer is reachable — and **Sound**, which
  mutes/unmutes the chimes and stays in sync with Settings → Features →
  Sound. That Settings row also sets the chime volume to Low, Med or High,
  playing a chime at the level you pick. The drawer stays out of the way while a dialog is open or the
  screen is asleep.

  <img src="images/ui/full/quick-settings.png" alt="Quick settings drawer with Power and Printer tiles" width="360">

- **Sleep**: the console dims its backlight to 20 % after the **Dim after**
  time (Settings → Sleep; 1–30 min or *Never*, 5 min by default) and can go
  into a deep-idle "sleep" tier (backlight off, reduced network cadence) after
  the **Sleep after** time — any touch, new tag, or weight change wakes it.
- **Scale status LED**: red = no WiFi, blue = WiFi up but console
  unreachable, green = fully connected. With several consoles: green = all
  reachable, blue = only some, red = none.

See the [configuration reference](configuration.md) for the settings behind
several of these (poll intervals, sleep timeout, and more).
