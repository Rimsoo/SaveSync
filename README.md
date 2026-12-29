# SaveSync

> [!NOTE]
> Main repository: [Forgejo](https://forgejo.aaaoz.fr/Rimso/SaveSync) · Mirror: [GitHub](https://github.com/Rimsoo/SaveSync) (kept in sync automatically).
> Issues and feedback are welcome on GitHub.

**Sync your game saves between a Nintendo Switch and Steam Cloud — directly from the Switch.**

SaveSync is a Switch homebrew that signs in to your Steam account (by scanning a QR code with
the Steam mobile app), compares your Switch saves with your Steam Cloud saves, and copies them
in either direction. When a game uses a different save format on each platform, SaveSync
converts it on the fly.

> ⚠️ Unofficial project, not affiliated with Valve or Nintendo. SaveSync talks to Steam the same
> way the official Steam client does, but it is not an official client. Use it at your own risk.
> Requires a Switch running custom firmware (Atmosphère).

## Features

- **QR code sign-in** with the Steam mobile app: your password is never typed on the Switch.
- **Two-way sync**: Steam → Switch and Switch → Steam, slot by slot.
- **Format conversion** when needed (e.g. Hollow Knight: encrypted on PC, plain JSON on Switch;
  Ori and the Blind Forest: object IDs renamed by the Switch port; Ren'Py games such as Slay the
  Princess: Switch file header and save signatures redone with the console's key).
- **Change detection**: SaveSync remembers the state of each save at the last sync, so it knows
  which side changed. If both changed, it's a conflict and **you** choose which version to keep.
- **Backups before every write**, on the SD card: the whole Switch save before writing to it,
  the current cloud file before replacing it on Steam. **Any backup can be restored** from the
  app (**−** on a game), and a restore is itself backed up first, so it can be undone too.
- **Warns before replacing a save that looks more advanced** than the one being copied.
- **Never deletes anything on Steam**: it only replaces the save files it syncs; the game's own
  backup files (`.bak`, per-version copies…) are left untouched.
- **Fast start**: games are only checked when you open them.
- **Safe by design**: a game that is not on your Steam account (bought, free or shared through
  Steam Families) cannot be synced.
- English and French interface (follows the console language, switchable with **Y**).

## Supported games

Game profiles live in [`homebrew/romfs/games.ini`](homebrew/romfs/games.ini).

| Game | Status | Conversion |
|---|---|---|
| Hollow Knight | ✅ verified | PC (AES-encrypted) ↔ Switch (plain JSON) |
| Nine Sols | ✅ verified | none (same format) |
| Hades II | ✅ verified | none (multi-file slots) |
| Ori and the Blind Forest: Definitive Edition | 🟡 unverified | object IDs renamed (`converter = ori`), both directions loaded in game |
| Hollow Knight: Silksong | 🟡 unverified | same as Hollow Knight |
| Slay the Princess - The Pristine Cut | 🟡 unverified | Ren'Py (`converter = renpy_switch`): `persistent` both ways, save slots PC → Switch only (the PC's older Ren'Py can't load Switch saves); written to the Switch, in-game load not confirmed yet |
| Hades | 🟡 unverified | none (multi-file slots) |
| Absolum, Dispatch, Monument Valley 2 | 🟡 unverified | none |
| ~60 more from the community (Celeste, Into the Breach, Cult of the Lamb, Dragon's Dogma, Tales of Vesperia, Slay the Spire, Cuphead…) | 🟡 unverified / 🟠 experimental | none, renames, or `transform` (zlib, header, padding, encryption) |

> [!TIP]
> **Help verify the catalog!** Most profiles have never been tested on a real console. If you
> try one, please open a [game test report](https://github.com/Rimsoo/SaveSync/issues/new?template=game_report.yml)
> (a few clicks: game, direction, did it load?). It is how profiles get marked as verified.

See [docs/GAMES.md](docs/GAMES.md) for details and the **wanted list**: games whose Steam
side is already known and that only need someone to check their Switch save.

**Experimental** profiles (red badge) go one step further: some file names are guessed,
usually the Switch ones, assumed identical to PC.

**Unverified** profiles are shown with an orange badge and an extra warning before any write:
they are based on research but nobody has tested them for real yet. If you try one, please
open an issue to report whether it works, so it can be marked as verified.

### Adding a game

1. Get the Steam Cloud file names of the game, even if you don't own it:
   ```bash
   python tools/steamcloud.py login        # once
   python tools/cloudconfig.py <appid>
   ```
2. Find where the game stores its save inside the Switch save data: JKSV backups are handy, or
   build `tools/savedump` (edit its title list) to copy the saves of several games to the SD card.
3. Add a section to `games.ini`:
   ```ini
   [Stardew Valley]
   switch = 0100E65002BB8000
   steam = 413150
   status = unverified
   map = %WinAppDataRoaming%StardewValley/Saves/*/** => */**
   ```
   In patterns, `#` matches a slot number, `*` a name, and a final `**` a whole folder synced
   as one save. `combine = yes` groups several files of the same slot into one save, and
   Steam variables like `{Steam3AccountID}` are supported. You can test a profile without rebuilding by putting it in
   `sdmc:/switch/savesync/games.ini` on the SD card (it overrides the built-in list).
4. Only map real save slots — never settings files or the backup copies the PC game makes.

## Install

1. Download `savesync.nro` from the [Releases page](https://forgejo.aaaoz.fr/Rimso/SaveSync/releases) and copy it to `sdmc:/switch/savesync/savesync.nro`.
2. Launch it from the Homebrew Menu (or Sphaira) **in title mode**: hold R while starting any game. Avoid launching it from the Album applet: it has very little memory, and a crash there takes down the whole console.
3. Scan the QR code with the Steam mobile app (Steam Guard tab → QR icon).

**Close the game before syncing it**: a running game locks its save.
**Make sure the console clock is correct**: a wrong date makes every HTTPS connection fail.

### Files on the SD card

| Path | Content |
|---|---|
| `sdmc:/switch/savesync/session.txt` | Your Steam session (refresh token). **Keep it private.** Sign out in the app to delete it. |
| `sdmc:/switch/savesync/backups/` | Backups made before each write |
| `sdmc:/switch/savesync/state/` | Fingerprints of the last sync, per game |
| `sdmc:/switch/savesync/history.txt` | Log of the sync operations |
| `sdmc:/switch/savesync/config.txt` | Settings (language) |
| `sdmc:/switch/savesync/games.ini` | Optional extra / overriding game profiles |

## Security & privacy

- **No password on the Switch**: you sign in by scanning a QR code with the Steam mobile app,
  through Steam's official sign-in service. Steam Guard stays in charge of approving it.
- **Only Valve servers are contacted**: the Steam Web API (sign-in), Steam's connection
  servers (the same protocol as the Steam client) and the Steam Cloud file servers that
  Steam itself points to. No telemetry, no third-party server.
- **Your session stays on your SD card** (`session.txt`, see above). Anyone with that file can
  use your Steam session: don't share it. Signing out in the app deletes it, and you can revoke
  it anytime from the Steam mobile app or the Steam website (*Deauthorize all devices*).
- **Open source**: everything the app does is in [`homebrew/source`](homebrew/source).
- As with any homebrew, keep your modded console away from Nintendo's servers
  (e.g. with 90DNS or an emuMMC kept offline).

## Controls

| Button | Action |
|---|---|
| ↑ ↓ | Navigate |
| A | Open a game / apply the suggested sync |
| X | Keep the Switch version (upload to Steam) · Refresh (game list) |
| Y | Keep the Steam version (copy to Switch) · Change language (game list) |
| B | Back / cancel |
| − | Sign out of Steam |
| + | Quit |

## Build

Requires [devkitPro](https://devkitpro.org/wiki/Getting_Started) with `switch-dev`,
`switch-curl`, `switch-mbedtls` and `switch-zlib` (on Arch Linux: `sudo bash tools/setup_arch.sh`).

```bash
cd homebrew
make
```

## How it works

- **Sign-in**: `IAuthenticationService` QR flow over HTTPS; the refresh token is stored on the SD card.
- **Steam Cloud**: the public Web API does not allow player tokens to use `ICloudService`, so
  SaveSync uses the Steam client protocol (CM servers over WebSocket + protobuf), like the
  official client: `Cloud.EnumerateUserFiles`, `ClientFileDownload`, `BeginAppUploadBatch`,
  `ClientBeginFileUpload`, `ClientCommitFileUpload`, `CompleteAppUploadBatchBlocking`.
- **On the Switch**: TLS through the system SSL service, a minimal WebSocket client and protobuf
  encoder written in C, saves read and written with libnx (`fsOpen_SaveData` + commit).

### Repository layout

| Folder | Content |
|---|---|
| `homebrew/` | The Switch app (C, libnx) |
| `tools/` | PC tools: Python prototype of the Steam Cloud client (`steamcloud.py`), Steam Cloud config lookup for any game (`cloudconfig.py`), Hollow Knight converter (`hk_convert.py`), `savedump/` (homebrew that copies the Switch saves of a list of games to the SD card), icon generator, dev helpers to drive the console remotely with sys-botbase (`botbase.py`, `devrun.py`, need `SWITCH_IP`) |

## Credits

- [libnx](https://github.com/switchbrew/libnx) and devkitPro
- [QR Code generator library](https://www.nayuki.io/page/qr-code-generator-library) by Project Nayuki (MIT)
- [stb_truetype / stb_image](https://github.com/nothings/stb) by Sean Barrett (public domain)
- Steam protocol definitions documented by [SteamDatabase/Protobufs](https://github.com/SteamDatabase/Protobufs)
- Game catalog: the GBAtemp community ("Successful savegame transfers between PC and Switch"
  and the shared saves), [ns-cross-save-games](https://ns-cross-save-games.github.io/),
  [Ludusavi manifest](https://github.com/mtkennerly/ludusavi-manifest),
  [EdiZon configs](https://github.com/WerWolv/EdiZon_CheatsConfigsAndScripts),
  [hollow-sync](https://github.com/ArixAR/hollow-sync),
  [CultOfTheLamb-SwitchToPCSaves](https://github.com/0dm/CultOfTheLamb-SwitchToPCSaves),
  [blai30/save-converters](https://github.com/blai30/save-converters) — see [docs/GAMES.md](docs/GAMES.md)

## License

SaveSync is released under the [GNU General Public License v3.0](LICENSE).
Bundled third-party code keeps its own license (MIT for qrcodegen, public domain / MIT for stb).
