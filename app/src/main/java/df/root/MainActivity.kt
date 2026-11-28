package df.root

import android.Manifest
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.os.PowerManager
import android.system.Os
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.viewModels
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.CheckCircle
import androidx.compose.material.icons.filled.Info
import androidx.compose.material.icons.filled.Warning
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.delay
import rigatoni534.apps.md3.Md3Theme
import rigatoni534.apps.md3.ShapeCache

class MainActivity : ComponentActivity() {

    companion object {
        /**
         * Read by [ExploitRunner.loadKsu]'s panic guard: `insmod` only runs while
         * the activity window is actually in front. Never remove.
         */
        @JvmField
        @Volatile
        var foreground = false
    }

    private val vm: RootViewModel by viewModels()
    private var wakeLock: PowerManager.WakeLock? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        setContent {
            Md3Theme {
                RootScreen(vm)
            }
        }
        askNotificationPermission()
        handleAutoboot()
    }

    override fun onResume() {
        super.onResume()
        foreground = true
    }

    override fun onPause() {
        foreground = false
        super.onPause()
    }

    override fun onDestroy() {
        wakeLock?.let { if (it.isHeld) it.release() }
        wakeLock = null
        super.onDestroy()
    }

    private fun handleAutoboot() {
        if (intent?.getBooleanExtra(BootReceiver.EXTRA_AUTOBOOT, false) != true) return
        setShowWhenLocked(true)
        setTurnScreenOn(true)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        val pm = getSystemService(POWER_SERVICE) as PowerManager
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "dfroot:autoboot").apply {
            acquire(10 * 60 * 1000L)
        }
        // onCreate runs before onResume; give the window a beat to actually come forward.
        window.decorView.postDelayed({ vm.runFull(vm.autoSoftReboot) }, 1500)
    }

    private fun askNotificationPermission() {
        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) !=
            PackageManager.PERMISSION_GRANTED
        ) {
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 0xB00)
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun RootScreen(vm: RootViewModel) {
    var showLog by rememberSaveable { mutableStateOf(false) }
    var showAdvanced by rememberSaveable { mutableStateOf(false) }

    LaunchedEffect(Unit) {
        while (true) {
            vm.refresh()
            delay(2000)
        }
    }

    Scaffold(
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                title = {
                    Column {
                        Text("DFRoot", style = MaterialTheme.typography.titleLarge)
                        Text(
                            "${BuildConfig.TARGET_DEVICE} · ${BuildConfig.TARGET_BUILD}",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                    }
                },
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background
                )
            )
        }
    ) { padding ->
        Column(
            modifier = Modifier
                .padding(padding)
                .fillMaxSize()
                .verticalScroll(rememberScrollState())
                .padding(horizontal = 16.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            StatusCard(vm)
            BootCard(vm)
            DeviceCard()
            LogCard(vm, showLog) { showLog = !showLog }
            AdvancedCard(vm, showAdvanced) { showAdvanced = !showAdvanced }
            Spacer(Modifier.height(24.dp))
        }
    }
}

@Composable
private fun StatusCard(vm: RootViewModel) {
    val ready = vm.ksuLoaded
    val container = when {
        vm.stage == Stage.FAILED -> MaterialTheme.colorScheme.errorContainer
        ready -> MaterialTheme.colorScheme.secondaryContainer
        else -> MaterialTheme.colorScheme.surfaceVariant
    }
    Card(
        shape = ShapeCache.smooth24,
        colors = CardDefaults.cardColors(containerColor = container),
        modifier = Modifier.fillMaxWidth()
    ) {
        Column(
            modifier = Modifier.padding(20.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Icon(
                    imageVector = if (ready) Icons.Filled.CheckCircle else Icons.Filled.Warning,
                    contentDescription = null
                )
                Spacer(Modifier.width(12.dp))
                Column {
                    Text(
                        text = if (ready) "Rooted" else "Root not active",
                        style = MaterialTheme.typography.titleLarge
                    )
                    Text(
                        text = when {
                            ready -> "KernelSU LKM loaded · jailbreak mode"
                            vm.hookActive -> "Root window open — KernelSU not loaded"
                            else -> "A reboot clears root. Run the exploit after every boot."
                        },
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
            }
            Text(vm.step, style = MaterialTheme.typography.bodyMedium)
            Button(
                onClick = { vm.runFull(vm.autoSoftReboot) },
                enabled = !vm.busy,
                shape = ShapeCache.smoothPill,
                modifier = Modifier
                    .fillMaxWidth()
                    .height(52.dp)
            ) {
                Text(if (ready) "Re-run" else "Root this device")
            }
        }
    }
}

@Composable
private fun BootCard(vm: RootViewModel) {
    Card(shape = ShapeCache.smooth24, modifier = Modifier.fillMaxWidth()) {
        Column(Modifier.padding(horizontal = 20.dp, vertical = 8.dp)) {
            SwitchRow(
                title = "Start at boot",
                subtitle = "Notify + auto-load after a reboot",
                checked = vm.bootStart
            ) { vm.setStartAtBoot(it) }
            HorizontalDivider()
            SwitchRow(
                title = "Auto soft reboot",
                subtitle = "Used when the exploit needs a clean boot",
                checked = vm.autoSoftReboot
            ) { vm.setSoftReboot(it) }
        }
    }
}

@Composable
private fun SwitchRow(
    title: String,
    subtitle: String,
    checked: Boolean,
    enabled: Boolean = true,
    onChange: (Boolean) -> Unit
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .padding(vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Column(Modifier.weight(1f)) {
            Text(title, style = MaterialTheme.typography.bodyLarge)
            Text(
                subtitle,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
        Switch(checked = checked, onCheckedChange = onChange, enabled = enabled)
    }
}

@Composable
private fun DeviceCard() {
    val kernel = remember {
        runCatching { Os.uname().release }
            .getOrNull()
            ?: System.getProperty("os.version")
            ?: "unknown"
    }
    Card(shape = ShapeCache.smooth24, modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier.padding(20.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp)
        ) {
            Text("Device", style = MaterialTheme.typography.titleMedium)
            InfoRow("Model", Build.MODEL)
            InfoRow("Codename", Build.DEVICE)
            InfoRow("Build", Build.DISPLAY.substringAfterLast('.').ifBlank { Build.DISPLAY })
            InfoRow("Android", "${Build.VERSION.RELEASE} · SDK ${Build.VERSION.SDK_INT}")
            InfoRow("Kernel", kernel)
            InfoRow("ABI", Build.SUPPORTED_ABIS.firstOrNull() ?: "unknown")
        }
    }
}

@Composable
private fun InfoRow(label: String, value: String) {
    Row(Modifier.fillMaxWidth()) {
        Text(
            text = label,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.width(86.dp)
        )
        Text(value, style = MaterialTheme.typography.bodySmall)
    }
}

@Composable
private fun LogCard(vm: RootViewModel, expanded: Boolean, onToggle: () -> Unit) {
    Card(shape = ShapeCache.smooth24, modifier = Modifier.fillMaxWidth()) {
        Column(Modifier.padding(20.dp)) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Icon(Icons.Filled.Info, contentDescription = null, modifier = Modifier.size(20.dp))
                Spacer(Modifier.width(12.dp))
                Text(
                    text = "Log",
                    style = MaterialTheme.typography.titleMedium,
                    modifier = Modifier.weight(1f)
                )
                TextButton(onClick = onToggle) { Text(if (expanded) "Hide" else "Show") }
            }
            if (expanded) {
                val tail = remember(vm.log) {
                    vm.log.lines().takeLast(40).joinToString("\n")
                }
                SelectionContainer {
                    Text(
                        text = tail.ifBlank { "(no output yet)" },
                        fontFamily = FontFamily.Monospace,
                        fontSize = 11.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
            }
        }
    }
}

@Composable
private fun AdvancedCard(vm: RootViewModel, expanded: Boolean, onToggle: () -> Unit) {
    var cmd by remember { mutableStateOf("") }
    Card(shape = ShapeCache.smooth24, modifier = Modifier.fillMaxWidth()) {
        Column(Modifier.padding(20.dp)) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Text(
                    text = "Advanced",
                    style = MaterialTheme.typography.titleMedium,
                    modifier = Modifier.weight(1f)
                )
                TextButton(onClick = onToggle) { Text(if (expanded) "Hide" else "Show") }
            }
            if (expanded) {
                Column(
                    modifier = Modifier.padding(top = 4.dp),
                    verticalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        OutlinedButton(
                            onClick = { vm.launchOnly(vm.autoSoftReboot) },
                            enabled = !vm.busy && !vm.launching,
                            modifier = Modifier.weight(1f)
                        ) { Text("Launch Root") }
                        OutlinedButton(
                            onClick = { vm.loadOnly() },
                            enabled = !vm.busy,
                            modifier = Modifier.weight(1f)
                        ) { Text("Load KernelSU") }
                    }
                    OutlinedTextField(
                        value = cmd,
                        onValueChange = { cmd = it },
                        singleLine = true,
                        label = { Text("root shell command") },
                        modifier = Modifier.fillMaxWidth()
                    )
                    Button(
                        onClick = { vm.runShell(cmd) },
                        enabled = cmd.isNotBlank(),
                        shape = ShapeCache.smoothPill,
                        modifier = Modifier.fillMaxWidth()
                    ) { Text("Run as root") }
                    Text(
                        text = "Each command runs in a fresh shell, so state is not kept. " +
                            "Keep commands under ~70 characters.",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
            }
        }
    }
}
