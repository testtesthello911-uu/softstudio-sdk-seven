# SDK 7 — reSIProcate-based Android SIP SDK

**Status: Wave 2a R1 — repo setup (2026-12-08). Upstream copy + SDK layer only; no implementation work yet.**

This repo is the Soft Studio **SDK 7** development tree: a full copy of
upstream [reSIProcate](https://github.com/resiprocate/resiprocate) at
**1.16.0 (master HEAD, last upstream push 2026-12-07)** — forked, not vendored,
so the complete upstream history, tags and branches are present — plus the
Soft Studio Android AAR layer in `resipsdk/`.

- Upstream license: **Vovida Software License v. 1.0** — see `LICENSE.md`
  (upstream file, unchanged). Source stays private-able: Vovida is a
  permissive BSD-style license.
- Voice quality is the #1 priority for SDK 7 (target: at/above SDK One MOS 4.43).
- No built-in DNS anywhere (phone/system DNS only). No APK in this repo
  (AAR-only delivery; the user builds the calling app himself).
- GitHub Actions are **disabled** on this repo for now (set at fork time, R1):
  upstream ships four push-triggered CI workflows (Linux/Windows/docs/fuzz)
  that would burn Sub One Actions minutes on every push. Wave 2 re-enables
  Actions when the AAR workflow is wanted:
  `PUT /repos/testtesthello911-uu/softstudio-sdk-seven/actions/permissions`
  `{"enabled": true}`.

## Layout

| Path | What it is |
|---|---|
| `resip/`, `rutil/`, `resip/dum/`, `resip/recon/`, `media/`, `reflow/`, `reTurn/`, `repro/`, `apps/`, `contrib/`, `tfm/`, `p2p/` | Upstream reSIProcate 1.16.0 (master HEAD), unmodified |
| `LICENSE.md`, `README.md`, `AUTHORS`, `CHANGELOG.md` | Upstream files, unmodified |
| `resipsdk/` | **Soft Studio SDK layer (Phase 2, newest — see below):** JNI + Java API (`com.softstudio.resipsip`), RTP/media engine, Opus/G.711/G.722/G.729/iLBC/AMR-NB, additive voice (WebRTC APM + Speex + SpanDSP PLC + RNNoise), adaptive jitter buffer, FEC/PLC, SRTP (SDES + DTLS), SIP MESSAGE chat, hangup watcher, Presence, session timers (RFC 4028), `build_deps.sh` (third-party deps), `build.gradle`, host tests (`*_test.c`) + `verify_resiprocate_aar.sh` |
| `resipsdk/thirdparty/rnnoise/` | RNNoise source zip (fetched by `build_deps.sh` at build time if missing) |
| `resipsdk/webrtc-cross/` | Meson cross files for webrtc-audio-processing 1.3 → Android (arm64-v8a, armeabi-v7a) |
| `.github/workflows/resiprocate-build-aar.yml` | CI: host build + host tests + ON/OFF AAR build (runs when Actions are re-enabled) |
| `build.gradle`, `settings.gradle`, `settings-sdk.gradle`, `gradle.properties`, `gradlew*`, `gradle/wrapper/` | Android/Gradle entry points — `./gradlew -c settings-sdk.gradle :resipsdk:assembleRelease` builds the AAR only; no demo app in this repo |

## SDK layer provenance (R1 decision, verified 2026-12-08)

Two local trees existed: `resiprocate-work/new/` and `resiprocate-work/standalone/`.
`standalone/` is the newer one in every respect and is what was layered here:

- Workflow: `standalone` (2026-11-30) has the `sip_call_test` step + `resipsip_stack.cpp`
  in the watch/presence test links; `new/` (2026-11-29) has neither.
- `build_deps.sh`: `standalone` (2026-11-27) has the GCC 15 / CMake 4 / libtiff
  fixes; `new/` (2026-11-23) does not.
- `resipsdk/src/main/cpp/jbuf.h`: `standalone` has the `extern "C"` linkage fix;
  `new/` does not.
- `standalone/resipsdk/` is a strict superset of `new/resipsdk/` plus
  `consumer-rules.pro`, `smoke_test.cxx`, `thirdparty/`, `voice_test_opus.c`,
  `webrtc-cross/` (only `webrtc-cross/README.md` was taken from `new/`, where
  `standalone` lacked it).
- Upstream part of `standalone/` is **NOT** 1.16.0: it is 1.15.0-era master
  (`e0d9f9fe`, `VERSION 1.15.0`, docs pruned, `LICENSE.md`/`README.md` missing).
  The upstream in this repo comes from the fork (master HEAD = 1.16.0), so the
  R1 layer commit adds **zero** upstream-file modifications — the diff vs
  upstream is exactly the SDK layer listed above.

## Clone / branch instructions (Wave 2 workers)

```sh
git clone https://github.com/testtesthello911-uu/softstudio-sdk-seven.git
cd softstudio-sdk-seven
git checkout -b wave2/<topic>   # one branch per work item; PRs to master
```

- Default branch: `master` (= upstream master HEAD at fork time + R1 layer commit).
- Upstream sync: `git remote add upstream https://github.com/resiprocate/resiprocate.git`
  then `git fetch upstream` — the fork keeps full upstream history.
- Do **not** push to Main (`softstudiobd/muse`) from here — finished-work
  Main return is a separate, user-directed step. Do **not** privatise this repo
  until the coordinator says so.
- AAR build (once Actions are re-enabled): push to a branch and run the
  `resiprocate-build-aar` workflow; or locally
  `./gradlew -c settings-sdk.gradle :resipsdk:assembleRelease`.

## What is NOT here yet (Wave 2+)

Media-engine completion (DTMF send/receive, full Wave 2 media work), MOS
measurement, and the ON/OFF AAR release — see `~/workspace/sdk-seven-work/`
(W1 recon, W2 media design, W3 API/platform/license) for the plan.
