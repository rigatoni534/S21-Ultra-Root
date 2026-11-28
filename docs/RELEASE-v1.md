# S21 Ultra Root — v1.0.0

First public release of a working root for the **Samsung Galaxy S21 Ultra
(SM-G998U, `p3q`, build `G998USQSJHZB1`, Android 15)** — no bootloader unlock,
no Odin, no boot-partition writes.

Built on [diabl0w/DFRoot](https://github.com/diabl0w/DFRoot) (DirtyFrag,
CVE-2026-43284) with a from-source **KernelSU** LKM ported to this vendor kernel.

> [!WARNING]
> Per-firmware port. Kernel symbols, `vermagic` and the Samsung KDP/RKP/DEFEX
> layer are specific to `G998USQSJHZB1`. Nothing here is drop-in for another
> build. Root does not survive a reboot — the module is loaded after each boot.

## Downloads

| File | Size | SHA-256 |
| --- | --- | --- |
| `DFRoot-1.0.0.apk` | 37,346,266 B | `03b9067177a726c1b78e06906a0ea88dc8d89ee1d7efdf4407492bd903cef13e` |
| `KernelSU_v3.2.5-o1s_32601-signed.apk` | 3,278,380 B | `2f1397e79da490bab8a83007f11083134ad37bc964c64348904a5c86388b0cd8` |

Both APKs are required: DFRoot runs the exploit and loads the module; the
manager is how you grant superuser and manage modules.

## What's new

**DFRoot app — rewritten UI**
- Kotlin + Compose, built with the [md3](https://github.com/rigatoni534/PastaPlayer)
  Material 3 design system: one status card, one primary **Root this device**
  button, a device/build card (`SM-G998U · p3q · G998USQSJHZB1 · Android 15 ·
  kernel · ABI`), a collapsible log and an **Advanced** section holding the old
  two-step flow, the stateless root shell and the soft-reboot switch.
- Launcher icon (adaptive + monochrome), `android:debuggable` removed,
  version `1.0.0` (versionCode 10).
- The exploit path, the foreground panic guard and the boot flow are unchanged.

**No more misleading "Failed to grant root!" banner**
- The manager's root probe used libsu's shell check, which requires `uid=0`.
  This build deliberately keeps `uid=2000` (real uid 0 reboots the phone), so the
  warning fired even when root worked. The probe is now capability-based
  (`CAP_DAC_OVERRIDE`, `CAP_SETUID`, `CAP_SYS_MODULE`, `CAP_SYS_ADMIN`) with a
  short settle delay and a retry on a fresh shell.

**Manager now actually crowns**
- The kernel's crown check rejected the manager's signing certificate:
  `CERT_MAX_LENGTH` was 1024 bytes and the project certificate is 1332, so every
  attempt logged `cert length overlimit` and stopped before hashing. Raised to
  2048. KernelSU now reports **Working `<LKM>` [Jailbreak mode]**.
- The Superuser screen no longer spins forever: libsu's root service never
  connects on a caps-only root, so the app list now falls back to an in-process
  package scan after a 4 s wait. Modules and per-app permissions are usable.

**Build fixes**
- CMake include path is passed via `include_directories()` instead of a raw
  `-I` flag, so project paths containing spaces build.
- `md3` gained the missing `Typography` import; version-catalog aliases aligned.

## Install / upgrade

```sh
adb install -r DFRoot-1.0.0.apk
adb uninstall me.weishu.kernelsu          # signature changed — must be removed first
adb install -r KernelSU_v3.2.5-o1s_32601-signed.apk
```

Then open **DFRoot → Root this device** and wait for the module to load.

If the manager shows *Not installed* after loading, its crown hint is stale —
see the README section "Crowning the manager (and the hint APK)". The crown is
evaluated at module load, so reload the module after replacing the manager.

## Verified on device

| Check | Result |
| --- | --- |
| `su -c 'sleep 2; id'` | `uid=2000(shell)` — expected (caps-only root) |
| `CapEff` | `0000003fffffffff` (full set) |
| KernelSU mounts | 7 |
| Manager | Working `<LKM>` [Jailbreak mode], v32601-2 |
| Superuser list | loads, per-app permissions editable |
| Module list | loads |
| Kernel log | `cert size=1332 expected=1332` → `Crowning manager: me.weishu.kernelsu` |

## Known limits

- No real `uid=0` — attaching uid-0 credentials resets the device in ~50 ms.
  Apps that test `geteuid() == 0` will report "not rooted"; capability and
  file-system checks pass.
- No Zygisk injection (LSPosed installs but never injects).
- No `overlayfs` near `/system` — it hard-locks this kernel.
- Modules are managed by `mrun.sh` + `ksudshim.sh`, not the `ksud` daemon.
- The manager still shows the upstream "32680 is available" notice; the
  KernelSU **v3.3.1** merge (UAPI 2 → 5) is planned but not part of v1.

## Credits

- [diabl0w/DFRoot](https://github.com/diabl0w/DFRoot) — DirtyFrag exploit and stager.
- [tiann/KernelSU](https://github.com/tiann/KernelSU) — KernelSU kernel module and manager.
- [rigatoni534/PastaPlayer](https://github.com/rigatoni534/PastaPlayer) — the `md3` design system.
