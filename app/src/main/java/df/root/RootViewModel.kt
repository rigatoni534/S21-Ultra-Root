package df.root

import android.app.Application
import android.content.ComponentName
import android.content.Context
import android.content.pm.PackageManager
import android.os.Handler
import android.os.Looper
import android.util.Log
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.lifecycle.AndroidViewModel
import java.io.File
import java.util.concurrent.Executors

enum class Stage { IDLE, EXPLOITING, ROOTED, LOADING, READY, FAILED }

/**
 * Owns the DirtyFrag -> KernelSU bring-up.
 *
 * The exploit keeps a root "window" open for ~300s; `ExploitRunner.run()` blocks
 * while that window is served, so the combined flow must start it on its own
 * thread and then poll `/dev/df`, exactly like the auto-boot path always did.
 * `ExploitRunner.loadKsu()` closes the window early via `nativeCloseWindow()`.
 */
class RootViewModel(app: Application) : AndroidViewModel(app), IReporter {

    companion object {
        private const val TAG = "dfroot"
        private const val MAX_LOG = 120_000
    }

    var log by mutableStateOf("")
        private set
    var stage by mutableStateOf(Stage.IDLE)
        private set
    var step by mutableStateOf("Ready.")
        private set
    var busy by mutableStateOf(false)
        private set
    var launching by mutableStateOf(false)
        private set
    var hookActive by mutableStateOf(hasHook())
        private set
    var ksuLoaded by mutableStateOf(isKsuLoaded())
        private set
    var bootStart by mutableStateOf(isBootEnabled())
        private set
    var autoSoftReboot by mutableStateOf(prefs().getBoolean("auto_soft_reboot", true))
        private set

    private val main = Handler(Looper.getMainLooper())
    private val worker = Executors.newSingleThreadExecutor()
    private val cmdWorker = Executors.newSingleThreadExecutor()

    override fun report(msg: String) {
        Log.i(TAG, msg.trim())
        main.post {
            val next = log + msg
            log = if (next.length > MAX_LOG) next.takeLast(MAX_LOG) else next
        }
    }

    fun refresh() {
        hookActive = hasHook()
        ksuLoaded = isKsuLoaded()
        if (ksuLoaded && (stage == Stage.IDLE || stage == Stage.ROOTED)) {
            stage = Stage.READY
            if (step == "Ready.") step = "KernelSU is live."
        }
        if (!hookActive && !ksuLoaded && stage == Stage.ROOTED) {
            stage = Stage.IDLE
            step = "Root window closed."
        }
    }

    /** Exploit + settle + load, with the same foreground (panic) guard as auto-boot. */
    fun runFull(softReboot: Boolean) {
        if (busy || launching) return
        busy = true
        stage = Stage.EXPLOITING
        step = "Running the exploit…"
        log = ""
        worker.execute { fullFlow(softReboot) }
    }

    private fun fullFlow(softReboot: Boolean) {
        val app = getApplication<Application>()
        var rc = -1
        try {
            val exploit = Thread({
                try {
                    rc = ExploitRunner.run(app, this, softReboot, false)
                } catch (t: Throwable) {
                    report("\nexploit exception: $t\n")
                }
            }, "dfroot-exploit")
            exploit.start()

            // onCreate runs before onResume: wait for the window to actually be in front.
            for (i in 0 until 30) {
                if (MainActivity.foreground) break
                Thread.sleep(1000)
            }
            if (!MainActivity.foreground) {
                fail("Window is not open — aborted (panic guard).")
                return
            }

            step = "Waiting for the root window…"
            var ready = false
            for (i in 0 until 180) {
                if (File("/dev/df").exists()) {
                    ready = true
                    break
                }
                if (rc != -1 && rc != 0) break
                Thread.sleep(1000)
            }
            hookActive = hasHook()
            if (!ready) {
                fail("Exploit failed (rc=$rc). See the log.")
                return
            }

            stage = Stage.ROOTED
            step = "Exploit succeeded. Settling…"
            Thread.sleep(2000)

            if (!MainActivity.foreground) {
                fail("Window closed during settle — load aborted (panic guard).")
                return
            }

            stage = Stage.LOADING
            step = "Loading KernelSU…"
            ExploitRunner.loadKsu(app, this)
            ksuLoaded = isKsuLoaded()
            if (ksuLoaded) {
                stage = Stage.READY
                step = "KernelSU is live."
                BootReceiver.cancelBootNotification(app)
            } else {
                fail("KernelSU did not load. See the log.")
            }
        } catch (t: Throwable) {
            fail(t.toString())
        } finally {
            busy = false
            refresh()
        }
    }

    /** Advanced: exploit only, leaves the ~300s root window open. */
    fun launchOnly(softReboot: Boolean) {
        if (busy || launching) return
        launching = true
        stage = Stage.EXPLOITING
        step = "Running the exploit…"
        worker.execute {
            try {
                val rc = ExploitRunner.run(getApplication(), this, softReboot, false)
                hookActive = hasHook()
                stage = if (rc == 0) Stage.ROOTED else Stage.FAILED
                step = if (rc == 0) "Root window open. Tap “Load KernelSU”."
                else "Exploit failed (rc=$rc). See the log."
            } catch (t: Throwable) {
                fail(t.toString())
            } finally {
                launching = false
                refresh()
            }
        }
    }

    /** Advanced: load the module into an already-open root window. */
    fun loadOnly() {
        if (busy) return
        busy = true
        stage = Stage.LOADING
        step = "Loading KernelSU…"
        worker.execute {
            try {
                ExploitRunner.loadKsu(getApplication(), this)
                ksuLoaded = isKsuLoaded()
                stage = if (ksuLoaded) Stage.READY else Stage.FAILED
                step = if (ksuLoaded) "KernelSU is live." else "KernelSU did not load. See the log."
                if (ksuLoaded) BootReceiver.cancelBootNotification(getApplication())
            } catch (t: Throwable) {
                fail(t.toString())
            } finally {
                busy = false
                refresh()
            }
        }
    }

    fun runShell(cmd: String) {
        if (cmd.isBlank()) return
        cmdWorker.execute { ExploitRunner.sudShell(getApplication(), cmd) }
    }

    fun setStartAtBoot(enabled: Boolean) {
        val ctx = getApplication<Application>()
        ctx.packageManager.setComponentEnabledSetting(
            ComponentName(ctx, BootReceiver::class.java),
            if (enabled) PackageManager.COMPONENT_ENABLED_STATE_ENABLED
            else PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
            PackageManager.DONT_KILL_APP
        )
        bootStart = enabled
    }

    fun setSoftReboot(enabled: Boolean) {
        prefs().edit().putBoolean("auto_soft_reboot", enabled).apply()
        autoSoftReboot = enabled
    }

    fun failExternal(msg: String) = fail(msg)

    private fun fail(msg: String) {
        stage = Stage.FAILED
        step = msg
        report("\n$msg\n")
    }

    private fun prefs() = getApplication<Application>()
        .createDeviceProtectedStorageContext()
        .getSharedPreferences("dfroot", Context.MODE_PRIVATE)

    private fun isBootEnabled(): Boolean {
        val ctx = getApplication<Application>()
        return ctx.packageManager.getComponentEnabledSetting(
            ComponentName(ctx, BootReceiver::class.java)
        ) == PackageManager.COMPONENT_ENABLED_STATE_ENABLED
    }

    private fun hasHook(): Boolean =
        File("/dev/df").exists() || File("/dev/.sud").exists()

    private fun isKsuLoaded(): Boolean = runCatching {
        File("/proc/modules").readText().contains("kernelsu")
    }.getOrDefault(false)
}
