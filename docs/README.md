# Documentation

How AZ-MODS works, for building on it, contributing to it, or writing tools that
interoperate with it.

| Start here | For |
|---|---|
| [BUILDING.md](../BUILDING.md) | building the source and checking that it reproduces a release |
| [ARCHITECTURE.md](../ARCHITECTURE.md) | how the two libraries are organized and work inside the deck |
| [deck/README.md](../deck/README.md) | the deck-side scripts, how they reach a deck, and their tests |
| [CONTRIBUTING.md](../CONTRIBUTING.md) | bug reports and pull requests |
| [AZ-MODS SDK](https://github.com/paixaop/az-mods-sdk) | writing a community mod for this core, including the public [API reference](https://github.com/paixaop/az-mods-sdk/blob/main/docs/API.md) and [Guidelines](https://github.com/paixaop/az-mods-sdk/blob/main/docs/GUIDELINES.md) |

## File formats on the USB stick

| Document | Specifies |
|---|---|
| [USB-STICK.md](USB-STICK.md) | the folders AZ-MODS uses, every file under `MODS/`, how the deck chooses a USB and loads the mods at boot, the restart policy, the crash-loop guard, and every settings file the release builds read |
| [STEMS-FORMAT.md](STEMS-FORMAT.md) | `STEMS/`: how a folder is matched to a track, the stem files and their encoding, `source.json`, writing a folder safely |
| [DRUM-ROLLS-FORMAT.md](DRUM-ROLLS-FORMAT.md) | `DRUM ROLLS/`: banks, sample naming and order, accepted audio, writing a bank safely |
| [MOD-MENU-KEYS.md](MOD-MENU-KEYS.md) | the stable key of every official Mod Menu setting, as stored in `azmod.conf` and read by community mods |

## Systems

| Document | Explains |
|---|---|
| [UPDATES-AND-SIGNING.md](UPDATES-AND-SIGNING.md) | how a mods release travels from the release channel to a deck: the assets, the signed manifest, verification on the deck and in the desktop app, version rules, running a separate channel |
| [COMMUNITY-MODS-INTERNALS.md](COMMUNITY-MODS-INTERNALS.md) | the deck-side machinery behind Community Mods: the fetcher, its cache and catalog, the install pipeline, the core's checks, quarantine and crash blame |
| [LIBRARY-EDITING.md](LIBRARY-EDITING.md) | how Playlist Editing changes a rekordbox library on the USB and keeps `exportLibrary.db` and `export.pdb` consistent; the desktop app's backup and repair |
| [REMOTE-STEMS.md](REMOTE-STEMS.md) | making stems on a computer from the deck: discovery, pairing, the HTTP protocol, the security model |
| [ANALYSIS.md](ANALYSIS.md) | the built-in phrase and vocal extraction controls, worker, model assets and tests |

## SDK services inside the core

| Document | Explains |
|---|---|
| [Native Browse sources and text entry](COMMUNITY-MODS-INTERNALS.md#native-browse-sources-and-text-entry) | how the core hosts provider work, Browse routing and the keyboard dialog |
| [Stored track data](CORE-SDK-DATA.md) | USB library identity, saved cue and phrase formats, waveform windows |
| [Passive deck status](CORE-SDK-DECK-STATUS.md), [native capture](CORE-SDK-STATUS-NATIVE.md) | how the core qualifies and publishes native deck observations |
| [Load generations](CORE-SDK-LOAD-GENERATIONS.md), [native source identity](CORE-SDK-NATIVE-SOURCES.md) | how the core ties native loads and open files to a source owner |
| [Command dispatcher](CORE-SDK-COMMAND-DISPATCH.md), [native commands](CORE-SDK-NATIVE-COMMANDS.md) | request lifetime, native loop and cue dispatch, confirmation and persistence |
| [Core analysis service](CORE-SDK-TRACK-ANALYSIS.md) | how analysis qualifies inputs, reuses results and publishes to native owners |
| [Beatport login service](CORE-SDK-BEATPORT.md) | native login thread ownership, credential storage and test coverage |

## Working on the source

| Document | Covers |
|---|---|
| [FIRMWARE-SUPPORT.md](FIRMWARE-SUPPORT.md) | how one build runs on several deck firmwares, what happens on an unknown one, and how to add the next |
| [C-NATIVE-BOUNDARY.md](C-NATIVE-BOUNDARY.md) | typed C bindings, native unwind rules and service ownership |
| [TESTING.md](TESTING.md) | every level of testing, from the host tests to the developer emulator and a real deck |
| [SDK integration tests](CORE-SDK-AUTOMATION.md) | runners and controls for checking SDK service behavior in the core, emulator and deck |
| [LOGS.md](LOGS.md) | every log and status file on the deck, what is always written and what the diagnostics flag adds, limits, and collecting logs for a bug report |

Each document names the source files it describes. Where a document and the code disagree,
the code is what runs.
