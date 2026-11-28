# S21 Ultra Root — SM-G998U / p3q

Root on a bootloader-locked **Samsung Galaxy S21 Ultra (SM-G998U, codename `p3q`,
build `G998USQSJHZB1`, Android 15)** — no unlock, no Odin, no boot-partition writes.

Built on [diabl0w/DFRoot](https://github.com/diabl0w/DFRoot) (CVE-2026-43284,
"DirtyFrag"), with a from-source **KernelSU** LKM ported to this exact vendor kernel.

> [!WARNING]
> No responsibility for damage. This is a per-firmware port: kernel symbol
> addresses, `vermagic` and the Samsung KDP/RKP/DEFEX compatibility layer are
> specific to `G998USQSJHZB1`. Nothing here is drop-in for another build.
>
> Root does **not** survive a reboot — it is an LKM loaded after each boot.
> Never `rmmod` it, never flash anything, and never touch the boot partition.
> Do not create or rename `/data/system/packages.list` while the module is
> loaded: that fires a kernel fsnotify path that self-deadlocks.

## What's in here

| Path | What it is |
| --- | --- |
| `app/` | **DFRoot** app: drives the exploit, stages the module, loads KernelSU, gives you a root shell. Compose UI built with the `md3` design system. |
| `kernel-ksu/` | KernelSU **kernel module** (LKM) for this Samsung 5.4 vendor kernel, with the KDP/RKP/DEFEX layer. |
| `manager/` | KernelSU **manager** app (Crowns as manager only with a matching signing certificate — see below.) |
| `md3/` | The Material 3 design system used by the app UI (from [PastaPlayer](https://github.com/rigatoni534/PastaPlayer)). |
| `dfmod/`, `lkm/` | DirtyFrag stager / legacy module sources. |
| `scripts/` | Kernel build wrappers. |
| `docs/` | Screenshots and the v1 release notes. |

## Root model: capabilities, not uid 0

This device runs **FastUH/RKP**, and any credential that actually attaches
`uid=0` to a non-privileged task resets the device within ~50 ms (silent reboot,
no panic string). Three independent bisections confirmed it, including a
kworker-driven `COPY_CREDS` from a uid-0 context.

So the grant is **caps-only**: the calling task keeps `uid=2000` but receives the
full capability set (`CapEff=0x3fffffffff`), which is enough for real DAC bypass,
mounts, `insmod`, and reading `0700` root-only files.

Consequences you will actually see:

- `su -c 'sleep 2; id'` prints `uid=2000(shell) … CapEff=…ffff`. The `sleep` matters:
  the grant is deferred by ~50 ms and a bare `su -c id` exits first.
- Apps that check `geteuid() == 0` will report "not rooted". File-system and
  capability checks pass.
- The manager's root probe is capability-based for this reason — libsu's own
  check runs `id` and only accepts `uid=0`, which can never be true here.

## Using the app

1. Install **DFRoot** and the **KernelSU manager**.
2. Open DFRoot → **Root this device** (the exploit runs, then KernelSU loads).
3. The manager shows **Working — LKM — Jailbreak mode**.

**Start at boot** posts a notification after a reboot; tapping it opens DFRoot
full-screen, which runs the exploit and loads the module automatically. The load
is deliberately guarded: `insmod` is aborted if the activity window is not in
front, because a background load can panic the device.

**Advanced** keeps the manual two-step flow (`Launch Root`, `Load KernelSU`) and a
stateless root shell (`su -c` equivalent — one fresh `sh` per command).

## Building

Requirements: JDK 21, Android SDK platform **37.0**, build-tools **37.0.0**,
CMake 3.22.1, NDK **27.2.12479018**.

### The app

```sh
./build.sh            # -> ./dirtyfrag.apk
adb install -r dirtyfrag.apk
```

`local.properties` must point `sdk.dir` at your SDK. The app is signed with the
local debug key so it installs over `adb`.

### The kernel module

The module is built with the NDK's bare `clang`/`ld.lld` against the extracted
Samsung kernel source — no Kbuild, no bash:

```powershell
tools\link_ko.ps1 -Cfi
```

`-Cfi` is **mandatory** (the device kernel is CFI_CLANG + ThinLTO + SCS; a
non-CFI module panics at init). Output: `build/kobj/kernelsu_src.ko`.

Load it with a fresh KASLR address every boot:

```sh
insmod kernelsu_src.ko kln_addr=0x$(grep -E ' kallsyms_lookup_name$' /proc/kallsyms | awk '{print $1}') \
       nokprobe=1 allow_shell=1 nopolicy=1 dpolicy_inject=1
```

### The manager

```sh
cd manager
./build.sh            # -> app/build/outputs/apk/release/KernelSU_*.apk
```

Signing credentials live in `manager/sign.properties` (gitignored). The
`apksign` Gradle plugin reads **Gradle project properties**, not that file, so
`build.sh` loads it and passes `-PKEYSTORE_FILE`, `-PKEYSTORE_PASSWORD`,
`-PKEY_ALIAS` and `-PKEY_PASSWORD`. Without them Gradle silently signs with the
debug key and the kernel will never crown the result.

> [!IMPORTANT]
> The kernel only treats an APK as the manager when **both** its package is
> `me.weishu.kernelsu` and its v2 signing certificate matches the constants
> compiled into the module (`EXPECTED_SIZE` / `EXPECTED_HASH` in
> `tools/build_ksu.ps1`). If you re-sign the manager, recompute them:
>
> ```sh
> python tools/apk_cert.py manager.apk
> ```
>
> then rebuild the module. Otherwise the manager shows "Not installed".

**Certificate size limit.** `kernel-ksu/manager/apk_sign.c` copies the v2
certificate into a fixed buffer, `CERT_MAX_LENGTH` (2048 bytes since v1). The
project certificate is **1332 bytes**; the previous 1024-byte limit made every
crown attempt abort with `cert length overlimit` *before* the hash was compared,
which is why the manager sat on "Not installed" despite a correct
`EXPECTED_HASH`. A default RSA-2048 self-signed certificate is ~1.3 KB, so keep
`CERT_MAX_LENGTH` comfortably above the certificate you pin — or regenerate the
key with a shorter subject DN.

### Crowning the manager (and the hint APK)

A readdir scan of `/data/app` is unreliable on this Samsung build, so
`track_throne()` falls back to the APK path stored in
`/data/adb/ksu/.manager_apk`. Whatever path that file names must be a
**byte-identical copy of the manager you installed** — a stale copy carrying the
old signature is exactly how crowning fails silently (and with it, the
Superuser and Module tabs).

```sh
adb push manager/app/build/outputs/apk/release/KernelSU_*-release.apk \
  /data/local/tmp/ksu_hint/me.weishu.kernelsu-hint/base.apk
adb shell 'echo /data/local/tmp/ksu_hint/me.weishu.kernelsu-hint/base.apk > /data/adb/ksu/.manager_apk'
```

Crowning is evaluated **at module load** (and again when `packages.list`
changes), so reload the module after replacing the manager. Verify with:

```sh
adb shell dmesg | grep -E 'cert size|sha256|Crowning'
# throne: cert size=1332 expected=1332
# sha256: 764684f5…b1b4, expected: 764684f5…b1b4
# Crowning manager: me.weishu.kernelsu(uid=10423)
```

`mrun.sh hint` writes the installed APK's real path into `.manager_apk` and
works the same way, as long as the installed APK is the signed one.

## Known limits

- No real `uid=0` — see the root model above.
- No Zygisk injection (LSPosed installs but never injects).
- No `overlayfs` anywhere near `/system` — it hard-locks this kernel.
- Modules are managed by `mrun.sh` + `ksudshim.sh`, not the `ksud` daemon.

## Credits

- [diabl0w/DFRoot](https://github.com/diabl0w/DFRoot) — the DirtyFrag exploit and stager.
- [tiann/KernelSU](https://github.com/tiann/KernelSU) — KernelSU, which this module and manager are ported from.
- [rigatoni534/PastaPlayer](https://github.com/rigatoni534/PastaPlayer) — the `md3` Material 3 design system.
