# bloodborne-ios

The iOS app of Bloodborne (PS4, CUSA03173 1.09): the app shell, its build, signing and install
scripts, and what being an app on the iPhone means (touch controls, files, the launcher as its
interface). Private while it is a proof of concept. The game is the `runtime/` submodule
(bloodborne-runtime, on its `main`: the iOS code is behind `TARGET_OS_IPHONE` there since 2026-10-29) with the recompiler in `runtime/recomp/`; the launcher
is `launcher/`. bbcpu, the CPU layer, is [its own repository](https://github.com/bloodborne-native/bbcpu), at `runtime/bbcpu/`.

## Read first

- `README.md`: layout, build and install.
- The runtime's `docs/IOS_POC.md`: measurements, limits, findings.
- The runtime's `docs/COMPILER_ROADMAP.md`: the recompiler's and runtime's optimization roadmap.
- bloodborne-mac's `docs/ARCHITECTURE.md` ("Where code lives") and `docs/ROADMAP.md` section 9.

## Where code goes

- Here: the app shell, its scripts, touch controls' app side, file sharing, the launcher's iOS
  integration.
- In the runtime: anything about running the game on iOS (memory layout, system calls, Metal
  differences, the iOS builds of its libraries in `runtime/scripts/ios/`), and fixes the iPhone
  exposed that are not about the iPhone.
- In the launcher: its interface, one codebase for every platform.

## This machine

- The iPhone and the signing team: `BB_IOS_DEVICE`, `BB_IOS_TEAM`, `BB_IOS_IDENTITY` and
  `BB_IOS_BUNDLE_ID` in `CLAUDE.local.md` (ignored).
  Keep it unlocked (Auto-Lock: Never) for test runs; `devicectl` cannot launch on a locked phone.
- `runtime/deps` and `runtime/recomp/out` are links to the bloodborne-mac checkout's (built
  once; `deps` records absolute paths).

## Working rules

- The project's repositories and their rules: bloodborne-mac's `CLAUDE.md` (commits, credits,
  no game code, test titles, docs). They apply here.
- Test runs on the phone: `scripts/trial.sh NAME 'INI' '"ENV":"VALUE",...'` with
  `BB_TEST_TITLE` and `BB_TEST_DETAIL` in the environment (the banner says what runs). Logs in
  `out/logs/` (ignored; they contain addresses).
- Test runs of the launcher's app: `scripts/ios_probe_run.sh NAME 'ENV-JSON' [grab_title=0|1]`
  (one run with frame grabs, in English with the banner; exits 2 when the phone is locked or
  unreachable) and `scripts/ios_play.sh {start|act|hold|release|grab|stats|stop}` (a session
  driven step by step). Both use `scripts/lib_ios.sh` and write to `out/probes/` (ignored). The app's test mode
  is `BB_IOS_TEST=1` and its heavy diagnostics `BB_IOS_TEST=1` or `BB_IOS_DIAG=1`
  (`app/app_main.c`, `app/app_diag.c`); a launch from the Home Screen has neither.
- `xcrun devicectl device copy to` with `--remove-existing-content true` can empty the app's
  `Documents/` (game files, saves, DLC, `launcher.db`): the scripts never pass it.
- The app's defaults for the runtime's switches: the `defaults[]` table in `app/app_main.c`;
  `start()` sets the few that depend on the device or the launcher's settings.
- After `scripts/build-launcher.sh`, `codesign -d --entitlements :- .../Bloodborne.app` shows
  whether the team's `com.apple.developer.kernel.extended-virtual-addressing` and
  `com.apple.developer.kernel.increased-memory-limit` entitlements were signed in.
