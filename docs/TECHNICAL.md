# esp-slidetag — protocol reference

The wire format, for anyone porting this to another stack or debugging at
the frame level. Everything user-facing (transport recipe, size limit, Lab
conversion) is summarized in the README's Key facts section.

## Protocol recap

One BLE service `00002760-08c2-11e1-9073-0e8ac72e1001`:

| Characteristic | UUID suffix | Properties | Use |
|---|---|---|---|
| write | `...0e8ac72e0001` | write-no-response | commands + image pages |
| notify | `...0e8ac72e0002` | notify | replies |

```
command = "XTE" 01 <len> <sum of cmd+params> <cmd> <params>
page    = "XTE" 02 <len16 BE> <sum of bytes 7..> <page count> <index> <up to 1211 bytes>
reply   = "XTE" 04 <len> <sum> <cmd> <FF = ok> [bitmap of received pages]
```

A send is: clock sync (`07`), play in order (`1C`), delete all slides
(`1B` mode 3 action 5), then per slot: clear space (`01`), the pages, and save
(`1B` mode 3, action 2, or action 1 for the last slide, which is shown).

A slide is an `XTEK` file: 240×240 pixels, two per byte (black 0, white 1,
yellow 2, red 3, blue 5, green 6), each half run-length encoded, padded to at
least 4096 bytes. Per-slot capacity measured on real hardware: 24 pages, 29,064 B. Full details in
[slidetag-studio's protocol.js](https://github.com/umsie121/slidetag-studio/blob/main/js/protocol.js).

Notes:

* The tag uses a **rotating private BLE address** — always discover it by its
  advertised name, `MS01-Find My`, never by MAC.
* The tag sleeps. Press its button (blue LED flashing = advertising) before a
  send; start your scan *after* the press or you'll miss the window.
* Sending replaces every photo on the tag. Find My pairing is not touched.
  There is no protocol command to read photos back off the tag.
