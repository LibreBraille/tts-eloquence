# Eloquence (ReLoq-C) for Bread OS

`tts-eloquence` is the Eloquence speech engine ReLoq-C for Bread OS readers,
packaged for the Openbread feeds. It depends on `bread-speech-runtime` (>= 0.6-3)
and registers `openevv` / Eloquence (ReLoq-C) on every supported firmware.
NLS eReader firmware discovers changes immediately; Braille Reader firmware needs
a reboot. Select it in Settings > Speech.

This repository holds the provider, the warm-session code and one patch. The engine is
[hozosch/Reloq-C](https://github.com/hozosch/Reloq-C) revision
`63030d3d5334a87c2acba67ece74d798f4d639d7`, pinned by hash in the Openbread recipe
(`packages/tts-eloquence/package.yaml`). The build copies it and never modifies the
original. The catalogue has eight profiles for each of fifteen language variants:
American English profiles use voice IDs `v1` to `v8`, the others are named like
`de-DE-v1`. No external proprietary DLL or SYN file is needed.

## Provider protocol

`voices` lists ID, label and locale. `synthesize VOICE WPM` reads bounded UTF-8
from standard input and streams mono 16-bit WAV. `schema`, `option-values`,
`option-get KEY` and `option-set KEY VALUE` expose the engine settings. Settings
persist atomically in `/opt/etc/bread-speech/engines/openevv.conf`.
`NLS_AUDIO_ROOT` prefixes configuration and data paths for isolated tests.

Empty anatomy values use the selected voice preset. Common rate is the default;
native rate uses the preset speed unless overridden, and exact WPM uses a separate
saved value. A nonempty exact pitch overrides the voice pitch scale. EQ bands and
five filters apply when the equalizer is enabled. Frequencies at or above half the
sample rate stay saved but their filters are inactive. The presets use upstream's
Balanced (0/0/0 dB), Warm (4/0/-1), Bright (-1/0/4) and Smooth (0/-1/-4) gains.
Selecting a preset sets the three band values and leaves the enable switch alone.
Editing a band selects Custom, which keeps its last gains.

Community dictionaries are optional and start disabled. Personal Main, Root and
Abbreviations files use the native `.dic` format with absolute paths; personal
entries follow bundled entries and take priority. NVDA-format regex dictionaries
and online dictionary updates are not implemented. The package installs the
community `.dic` files under `/opt/share/tts-eloquence/dictionaries`.

## Warm sessions

In a managed speech backend (`BREAD_SPEECH_RUN`, or `NLS_SPEECH_RUN` on NLS eReader)
repeated requests with identical settings reuse one engine. Any voice, rate,
setting or dictionary change recreates it. Ordinary command-line calls stay cold.

`RELOQ_WARM_DISABLE=1` forces cold synthesis. `RELOQ_WARM_SOCKET` connects a
manually started private helper; it never autostarts outside a managed speech
context. `RELOQ_WARM_TRACE=1` reports helper and reuse status on stderr. The
private command `serve SOCKET [IDLE_SECONDS [AGE_SECONDS]]` is for isolated tests.

Each speech backend uses a root-only `eloquence` directory below its runtime path.
Startup and lifetime locks, executable and build identity checks, admission before
dispatch and inode-checked cleanup manage helper restarts and package replacement.
The helper exits after 120 idle seconds. After 15 minutes it stops accepting new
jobs and retires when the active job finishes; age alone never cuts audio.
Replacing or removing the package can cancel an active request of the old image.
Cancelling closes the request's control connection, stops synthesis and joins its
monitor before the next request. A failed helper can fall back to cold synthesis
before stdout is dispatched; partial audio is never replayed.

## The patch

`patches/0001-cache-immutable-ini-sections.patch` caches the location of INI
sections in the built-in multilingual settings blob, so engine startup no longer
scans it again for every lookup. Voice controls, audio rendering and cancellation
keep the upstream paths. `build.sh` applies it with no fuzz and stops if the
engine source does not match.

## Build and test

On Linux or WSL with Debian gcc, `arm-linux-gnueabihf-gcc` 14, make, patch and
Python 3:

```sh
sh build.sh /path/to/Reloq-C            # writes dist/
python3 test_provider.py
python3 test_ini_cache.py
python3 test_session.py
```

The build makes a host executable for the tests and a static Cortex-A5/VFPv3-D16
hard-float ARM executable. Host and ARM builds use separate copies of the engine
tree under `dist/`. Compiler and CPU flags are the same as in earlier releases.

The tests read `PROVIDER_DIR` (default `./dist`). Set `QEMU_ARM`, for example
`"qemu-arm -cpu cortex-a8 -r 5.10.0"`, to run the provider tests on the ARM
executable too; they are skipped otherwise. The cortex-a8 model checks the
ARMv7/Thumb-2/VFPv3 baseline and does not stand in for a reader.

- `test_provider.py`: catalogue, settings, audio, sandboxing, cancellation.
- `test_ini_cache.py`: the cached reader gives the same results as the original,
  and repeat lookups skip the full scan.
- `test_session.py`: warm-session protocol, audio and cancellation.
- `test_managed_session.py`: startup, directory permissions, replacement, stale
  state and fallback. Run as root on native Linux, not under QEMU; use the reader
  for the executable identity and autospawn checks.
- `test_pcm_parity.py --reference PATH`: all 53 settings, voices and rates against
  a provider built without the patch.

## Licenses

ReLoq's own code is GPL-3.0-or-later. The package installs the ReLoq and OpenEVV
licenses and notices; the OpenEVV notice separately identifies IBM/ETI-derived
language data and says it is not licensed under MIT. The Community, Unicode and SCOWL
notices are installed too. `Corresponding-Source` in the package names where the
source of this package is published.
