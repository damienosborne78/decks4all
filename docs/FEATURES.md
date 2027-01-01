# decks4all × Reloop Mixtour Pro — full feature & pro amendment

**Edition:** 1.6.23 · **Date:** 1 January 2027 · **Author:** Damien Osborne (fork of deck4all / Kim Schultz)

This is the complete amendment of the work done today: an Android build pipeline,
a from-scratch, hardware-verified **Reloop Mixtour Pro** MIDI map, and the day's
player features behind it. Every line below is tested on-device — a real
Mixtour Pro over USB on an Android device — not just drafted.

---

## 1. A professional, tested Android build pipeline

- **Linux x86_64 build scripts** for a personal debug APK (`platform/android/`)
  so iteration is fast and self-hosted.
- **SDL AAudio** audio backend with **friendly USB output names** — the picker
  shows `Reloop Mixtour Pro (USB)` instead of a raw 4-digit product id, and the
  AAudio friendly-name patch is persisted in `platform/android`.
- **All-Files-Access + "Add Music Folder" picker** for Android — pointed at the
  device's storage, tracks become reachable from the folder browser.
- **Android touch workarounds that matter:**
  - firmware's accelerometer no longer hijacks the controller as a joystick;
  - crossfader tap no longer misfires;
  - opening browse no longer selects or loads a track the moment you touch;
  - every Settings page got a visible **X** close button.
- Bigger deck-colour key pill + a key badge on the browser page.
- **WSOLA key-lock quieting** on tonal material (less phase warp when Key Lock
  is on).
- Debug APK released through GitHub Releases so **Obtainium** can install and
  update it in place (see `README.md`).

## 2. The built-in Reloop Mixtour Pro MIDI map (1.6.23)

A complete controller map, translated 1:1 from Algoriddim's official
*"Mixtour PRO SJ"* djay plist, and then every byte **captured and verified on
the actual hardware** (live MIDI capture on the target Android device).

Channel layout (fixed by the Mixtour):

| Channel | Meaning |
|---|---|
| ch 0 / 1 | Deck 1 / 2 transport + EQ + GAIN + fader (left/right halves) → Deck A / B |
| ch 15 | Mixer (crossfader, monitor/mix) |
| ch 4 / 5 | the 8 pads (Deck A / Deck B) |
| ch 8 / 9 | FX section for Deck A / Deck B |

### Transport (per deck; A = ch0, B = ch1)
PLAY/PAUSE, CUE, SYNC, LOOP (auto beat loop), beat-jump back, tempo +/‑ (pitch),
PFL (headphone cue). All mapped 1:1 from the factory map.

### Key Lock — **SHIFT + SYNC** (per deck)
- Holding **SHIFT** and pressing **SYNC** toggles Key Lock on that deck.
- The Mixtour sends note `0x29` (SYNC's shift layer) on the deck channel, so it
  is a clean hardware toggle — no shift-latching in software.
- **LED:** the SYNC/KEYLOCK BiLED lights while Key Lock is on. Key Lock **boots
  OFF** — and the LED is force-written on startup, so the off-state is actually
  shown instead of being skipped by the LED cache.

### Browsing, loading & re-analysis (mixer side, ch15)
- **Browse button** opens browse (note `0x06`).
- **Browse encoder scroll** (CC `0x00`): scroll the track list.
  - On the **main decks page**, turning the ring either way pushes you **into
    browse** — no click needed.
  - **In browse**, turn + SHIFT turns you back to the decks page (SHIFT is baked
    into a separate CC note, `0x01`).
- **Browse encoder click** (note `0x07`): activates the selected track/row.
  - While any menu is open, the ring **navigates** and the click **picks** — so
    dialogs are fully controllable from the controller, not just the touchscreen.
  - **SHIFT + click** opens the **BPM re-analysis menu** for the selected track.
- **Load** buttons (ch4/ch5 note `0x0A`): load the highlighted track onto
  Deck A / Deck B.

### BPM re-analysis (per track *or* whole folder)
Open with **SHIFT + browse-encoder click** on a highlighted track. The popup
gives you, *without touching the global Settings*:

- **THIS TRACK ONLY (AUTO)** — re-run the normal single-range analysis.
- **THIS TRACK — FORCE 60-120 / 70-140 / 80-160 / 90-180 / 100-200 / 110-220 /
  120-240 / 130-260 BPM** — re-analyse just that one track in a chosen range.
- **--- WHOLE FOLDER ---** (all in current folder): **AUTO** plus the same 8
  forced ranges, applied to every track in the current folder (not sub-folders).

Each re-analysis runs on a **background worker** (one thread per track for
single-track; one worker scanning the whole folder for folder-wide, so a big
library never floods the CPU). The track's BPM/beat grid update in place; the
global analysis range in Settings stays exactly as you left it.

### FX section (physical, per deck — ch8 A / ch9 B)
- **FX1 paddle** (note `0x05`): engage FX slot on that deck.
- **FX2** (SHIFT + paddle, note `0x00`): engage the second FX slot.
- **FX dry/wet knob** (CC `0x02`) and **param ◀ / ▶** (notes `0x03`/`0x04`).
- The FX section is a separate wet/dry so it never fights the deck's **FILTER**
  knob, which acts as the deck HPF (bipolar).
- The full FX section maps cleanly — both decks get bank prev/next and their own
  paddle + dry/wet.

### The 8 pads (RGB, per deck — ch4 A / ch5 B)
- **Hot cues / loops** with **full-bright RGB lighting**: blue, cyan, red,
  magenta, violet… — cleared pads show a dim blue so you can see the pad exists.
- **SHIFT + pad deletes that hot cue**; pad LEDs stay lit while SHIFT is held
  (both pad LED layers render, because the Mixtour swaps its LED output to the
  shift layer while SHIFT is held).
- START-held stem layout assigned per the factory map.

### Master tempo (browse side)
- **SHIFT + browse encoder** = **Master Tempo** nudge (Traktor-style) — baked
  into CC note `0x01`, mapped 1:1 from the factory map.

### LED & feedback — done right
- **Transport BiLEDs** (PLAY/CUE/SYNC/LOOP/PFL, LOAD, SHIFT) honour the
  manufacturer spec *(OFF=0x00, ON=0x7F)* — they no longer flash or latch to the
  wrong colour.
- **RGB pads** use the full-brightness bit (`colour | 0x40`) so hues aren't dimmed
  to 25%.
- A **force-full-sync on startup** writes off-by-default states (Key Lock off,
  deck stopped) so the controller is correct the moment it connects.
- LEDs are **only pushed when they change**, so the USB pipe isn't flooded.

## 3. Today's player features behind the map

- **Real Traktor-style Tempo Master** — SYNC is independent per deck and follows
  the playing master.
- **dB pre-fader meters** on BOTH decks; faders **start muted** (no blast on
  boot).
- **Browser position memory** — reopen browse and you're where you left off, not
  dumped to the top.
- **Vertical swipe-scroll** on the browse page and **tap-to-seek** on the
  overview strip.
- **SHIFT+SYNC Key Lock** for both decks with LED state.
- **Per-track / per-folder BPM re-analysis** with forced ranges.

## 4. Version & release

- Android `versionName 1.6.23`, `versionCode 16025`.
- Tag `1.6.23` released to `damienosborne78/decks4all`, debug APK + this
  cheatsheet attached, installable and updatable via **Obtainium**.

---

*For how to install and update via Obtainium, and for the printed cheatsheet,
see the repository `README.md` and `Mixtour-Pro-cheatsheet.pdf`. All work under
the GPL-3.0 licence of decks4all.*