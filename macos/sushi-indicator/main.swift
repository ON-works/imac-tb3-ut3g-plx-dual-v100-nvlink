// Sushi Indicator — macOS menu bar status + control for the local Sushi Qwen4 server.
// Modeled on the Linux GNOME top-bar indicator (v100-tray-indicator.py) from
// ON-works/imac-tb3-ut3g-plx-dual-v100-nvlink.

import AppKit
import UserNotifications

let homeDir = FileManager.default.homeDirectoryForCurrentUser
let sushiUsePath = homeDir.appendingPathComponent(".local/bin/sushi-use").path
let logsDir = homeDir.appendingPathComponent(".local/share/sushi/logs")
let actionLogURL = logsDir.appendingPathComponent("indicator-actions.log")
let loginPlistURL = homeDir.appendingPathComponent("Library/LaunchAgents/local.sushi.indicator.plist")
let openCodeAppURL = URL(fileURLWithPath: "/Applications/OpenCode.app")

// Action audit log (mirrors v100-tray-actions.log in the Linux indicator).
let actionLogQueue = DispatchQueue(label: "local.sushi.indicator.actionlog")

func logAction(_ kind: String, _ detail: String) {
    let formatter = ISO8601DateFormatter()
    formatter.formatOptions = [.withInternetDateTime]
    let clean = detail.replacingOccurrences(of: "\n", with: " | ")
    let line = "\(formatter.string(from: Date())) \(kind) \(clean.prefix(500))\n"
    actionLogQueue.async {
        try? FileManager.default.createDirectory(at: logsDir, withIntermediateDirectories: true)
        guard let data = line.data(using: .utf8) else { return }
        if FileManager.default.fileExists(atPath: actionLogURL.path) {
            if let fh = try? FileHandle(forWritingTo: actionLogURL) {
                defer { try? fh.close() }
                _ = try? fh.seekToEnd()
                try? fh.write(contentsOf: data)
            }
        } else {
            try? data.write(to: actionLogURL, options: .atomic)
        }
    }
}

struct Profile {
    let key: String
    let shortName: String
    let switcherArg: String
    let port: Int
    let launchdLabel: String
    let modelRef: String
    let logFile: String
    let menuTitle: String
}

let profiles: [Profile] = [
    Profile(
        key: "256k",
        shortName: "256K",
        switcherArg: "default",
        port: 18090,
        launchdLabel: "ai.sushi.serve-256k",
        modelRef: "sushi-local-256k/qwen4-sushi-256k",
        logFile: "sushi-18090-262k.log",
        menuTitle: "256K (default) — 262,144 ctx · LAN :18090"
    ),
    Profile(
        key: "32k",
        shortName: "32K",
        switcherArg: "fast",
        port: 18089,
        launchdLabel: "ai.sushi.serve-32k",
        modelRef: "sushi-local/qwen4-sushi",
        logFile: "sushi-18089-32k.log",
        menuTitle: "32K (fast) — 32,768 ctx · local :18089"
    ),
]

enum Phase {
    case stopped, starting, ready
}

struct ProbeResult {
    var phase: Phase = .stopped
    var profile: Profile? = nil
    var modelID: String? = nil
    var modelState: String? = nil
    var ctx: Int? = nil
    var loadedKeys: Set<String> = []
    var memoryLine: String = ""
}

// MARK: - Probing helpers (run on background queue)

func httpGet(port: Int, path: String, timeout: TimeInterval) -> (Int, Data)? {
    guard let url = URL(string: "http://127.0.0.1:\(port)\(path)") else { return nil }
    let cfg = URLSessionConfiguration.ephemeral
    cfg.timeoutIntervalForRequest = timeout
    cfg.timeoutIntervalForResource = timeout
    cfg.waitsForConnectivity = false
    let session = URLSession(configuration: cfg)
    defer { session.finishTasksAndInvalidate() }
    let sem = DispatchSemaphore(value: 0)
    var out: (Int, Data)?
    let task = session.dataTask(with: url) { data, resp, _ in
        if let http = resp as? HTTPURLResponse {
            out = (http.statusCode, data ?? Data())
        }
        sem.signal()
    }
    task.resume()
    if sem.wait(timeout: .now() + timeout + 0.5) == .success {
        return out
    }
    task.cancel()
    return nil
}

func launchctlLoaded(_ label: String) -> Bool {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/bin/launchctl")
    p.arguments = ["print", "gui/\(getuid())/\(label)"]
    p.standardOutput = FileHandle.nullDevice
    p.standardError = FileHandle.nullDevice
    do {
        try p.run()
        p.waitUntilExit()
        return p.terminationStatus == 0
    } catch {
        return false
    }
}

func fetchModelInfo(port: Int) -> (id: String, state: String?, ctx: Int?)? {
    guard let (code, data) = httpGet(port: port, path: "/v1/models", timeout: 1.5), code == 200 else { return nil }
    guard let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
          let arr = obj["data"] as? [[String: Any]],
          let first = arr.first else { return nil }
    return (first["id"] as? String ?? "", first["state"] as? String, first["context_length"] as? Int)
}

func memorySummary() -> String {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/usr/sbin/sysctl")
    p.arguments = ["-n", "vm.swapusage", "kern.memorystatus_vm_pressure_level"]
    let pipe = Pipe()
    p.standardOutput = pipe
    p.standardError = FileHandle.nullDevice
    do {
        try p.run()
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        p.waitUntilExit()
        guard let text = String(data: data, encoding: .utf8) else { return "" }
        let lines = text.split(separator: "\n").map { String($0) }
        guard let swapLine = lines.first else { return "" }

        var swap = "?"
        if let r = swapLine.range(of: #"used = ([0-9.]+)([KMGT])"#, options: .regularExpression) {
            let m = String(swapLine[r])
            let parts = m.replacingOccurrences(of: "used = ", with: "").split(separator: " ")
            if parts.count == 1 {
                let numStr = String(parts[0].dropLast())
                let unit = String(parts[0].last ?? "M")
                if let v = Double(numStr) {
                    let bytes: Double
                    switch unit {
                    case "K": bytes = v * 1024
                    case "M": bytes = v * 1024 * 1024
                    case "G": bytes = v * 1024 * 1024 * 1024
                    case "T": bytes = v * 1024 * 1024 * 1024 * 1024
                    default: bytes = v
                    }
                    if bytes >= 1024 * 1024 * 1024 {
                        swap = String(format: "%.2f GB", bytes / (1024 * 1024 * 1024))
                    } else {
                        swap = String(format: "%.0f MB", bytes / (1024 * 1024))
                    }
                }
            }
        }

        var pressure = "normal"
        if lines.count >= 2, let level = Int(lines[1].trimmingCharacters(in: .whitespaces)) {
            switch level {
            case 2: pressure = "warning"
            case 4: pressure = "critical"
            default: pressure = "normal"
            }
        }
        return "Memory: pressure \(pressure) · swap \(swap)"
    } catch {
        return ""
    }
}

func probeSystem() -> ProbeResult {
    var result = ProbeResult()
    result.loadedKeys = Set(profiles.filter { launchctlLoaded($0.launchdLabel) }.map { $0.key })

    for p in profiles {
        if let (code, _) = httpGet(port: p.port, path: "/health", timeout: 1.0), code == 200 {
            let info = fetchModelInfo(port: p.port)
            result.profile = p
            let state = info?.state
            result.modelID = info?.id
            result.modelState = state
            result.ctx = info?.ctx
            if state == nil || state == "ready" {
                result.phase = .ready
            } else {
                result.phase = .starting
            }
            break
        }
    }

    if result.phase == .stopped {
        if let p = profiles.first(where: { result.loadedKeys.contains($0.key) }) {
            result.profile = p
            result.phase = .starting
        }
    }

    result.memoryLine = memorySummary()
    return result
}

func runProcess(_ path: String, _ args: [String], env: [String: String]? = nil) -> (Int32, String) {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: path)
    p.arguments = args
    if let env = env { p.environment = env }
    let pipe = Pipe()
    p.standardOutput = pipe
    p.standardError = pipe
    do {
        try p.run()
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        p.waitUntilExit()
        return (p.terminationStatus, String(data: data, encoding: .utf8) ?? "")
    } catch {
        return (-1, "Failed to launch \(path): \(error.localizedDescription)")
    }
}

func runSushiUse(_ arg: String, completion: @escaping (Int32, String) -> Void) {
    DispatchQueue.global(qos: .userInitiated).async {
        var env = ProcessInfo.processInfo.environment
        env["HOME"] = homeDir.path
        env["PATH"] = "\(homeDir.path)/.local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
        let (status, output) = runProcess(sushiUsePath, [arg], env: env)
        DispatchQueue.main.async { completion(status, output) }
    }
}

func formatTokens(_ n: Int) -> String {
    return NumberFormatter.localizedString(from: NSNumber(value: n), number: .decimal)
}

// MARK: - App delegate

final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate, UNUserNotificationCenterDelegate {
    var statusItem: NSStatusItem!
    var menu: NSMenu!
    var probe = ProbeResult()
    var busyAction: String? = nil
    var startingSince: Date? = nil
    var refreshTimer: Timer? = nil
    var polling = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        UNUserNotificationCenter.current().delegate = self
        UNUserNotificationCenter.current().requestAuthorization(options: [.alert, .sound]) { _, _ in }

        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let button = statusItem.button {
            button.imagePosition = .imageLeading
        }

        menu = NSMenu(title: "Sushi Indicator")
        menu.autoenablesItems = false
        menu.delegate = self
        statusItem.menu = menu

        applyPresentation()
        pollNow()

        let t = Timer(timeInterval: 2.0, target: self, selector: #selector(timerFired), userInfo: nil, repeats: true)
        RunLoop.main.add(t, forMode: .common)
        refreshTimer = t
    }

    @objc func timerFired() {
        pollNow()
    }

    // MARK: Polling

    func pollNow() {
        if polling { return }
        polling = true
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let result = probeSystem()
            DispatchQueue.main.async {
                guard let self = self else { return }
                self.polling = false
                let prevPhase = self.probe.phase
                let prevKey = self.probe.profile?.key
                self.probe = result

                if result.phase == .starting {
                    if self.startingSince == nil || prevPhase != .starting || prevKey != result.profile?.key {
                        self.startingSince = Date()
                    }
                } else {
                    self.startingSince = nil
                }
                self.applyPresentation()
            }
        }
    }

    // MARK: Presentation

    func applyPresentation() {
        guard let button = statusItem.button else { return }

        let symbol: String
        let color: NSColor
        let title: String
        let tip: String

        if let busy = busyAction {
            symbol = "cpu"
            color = .systemOrange
            title = "Qwen4 …"
            tip = busy
        } else {
            switch probe.phase {
            case .ready:
                let p = probe.profile
                symbol = "cpu.fill"
                color = .systemGreen
                title = "Qwen4 \(p?.shortName ?? "")"
                tip = "Sushi ready — \(probe.modelID ?? "Qwen4") · \(p?.menuTitle ?? "")"
            case .starting:
                let p = probe.profile
                symbol = "cpu"
                color = .systemOrange
                title = "Qwen4 …"
                tip = "Sushi starting / loading model (\(p?.shortName ?? "") :\(p?.port ?? 0))"
            case .stopped:
                symbol = "cpu"
                color = .systemGray
                title = "Qwen4 off"
                tip = "Sushi server stopped"
            }
        }

        let sizeCfg = NSImage.SymbolConfiguration(pointSize: 14, weight: .semibold)
        let colorCfg = NSImage.SymbolConfiguration(paletteColors: [color])
        let cfg = colorCfg.applying(sizeCfg)
        let img = NSImage(systemSymbolName: symbol, accessibilityDescription: "Sushi status")?.withSymbolConfiguration(cfg)
        img?.isTemplate = false
        button.image = img

        let attrs: [NSAttributedString.Key: Any] = [
            .font: NSFont.systemFont(ofSize: 12, weight: .medium),
            .foregroundColor: NSColor.labelColor,
        ]
        button.attributedTitle = NSAttributedString(string: " " + title, attributes: attrs)
        button.toolTip = tip
    }

    // MARK: Menu

    func menuNeedsUpdate(_ menu: NSMenu) {
        menu.removeAllItems()

        func addInfo(_ text: String) {
            let mi = NSMenuItem(title: text, action: nil, keyEquivalent: "")
            mi.isEnabled = false
            menu.addItem(mi)
        }

        func addAction(_ title: String, enabled: Bool = true, action: Selector, key: String = "", state: NSControl.StateValue = .off) -> NSMenuItem {
            let mi = NSMenuItem(title: title, action: action, keyEquivalent: "")
            mi.target = self
            mi.isEnabled = enabled
            mi.state = state
            mi.representedObject = key
            menu.addItem(mi)
            return mi
        }

        // Live status header
        if let busy = busyAction {
            addInfo(busy)
        } else {
            switch probe.phase {
            case .ready:
                let p = probe.profile
                addInfo("Loaded: \(probe.modelID ?? "Qwen4")")
                addInfo("Profile: \(p?.menuTitle ?? "")")
                if let ctx = probe.ctx {
                    addInfo("Context: \(formatTokens(ctx)) tokens")
                }
            case .starting:
                let p = probe.profile
                let secs = startingSince.map { Int(Date().timeIntervalSince($0)) } ?? 0
                addInfo("Loading: Qwen4 \(p?.shortName ?? "")… (\(secs)s)")
                if let p = p {
                    addInfo("Profile: \(p.menuTitle)")
                }
            case .stopped:
                addInfo("Sushi server: Stopped")
                addInfo("Default OpenCode model: \(profiles[0].modelRef)")
            }
        }
        if !probe.memoryLine.isEmpty {
            addInfo(probe.memoryLine)
        }

        menu.addItem(.separator())

        // Load / Switch Profile submenu
        let switchItem = NSMenuItem(title: "Load / Switch Profile", action: nil, keyEquivalent: "")
        let sub = NSMenu(title: "Load / Switch Profile")
        sub.autoenablesItems = false
        for p in profiles {
            let active = probe.phase == .ready && probe.profile?.key == p.key
            let mi = NSMenuItem(title: p.menuTitle, action: #selector(selectProfile(_:)), keyEquivalent: "")
            mi.target = self
            mi.representedObject = p.key
            mi.state = active ? .on : .off
            mi.isEnabled = (busyAction == nil) && !active
            if active { mi.toolTip = "Currently loaded" }
            sub.addItem(mi)
        }
        switchItem.submenu = sub
        switchItem.isEnabled = (busyAction == nil)
        menu.addItem(switchItem)

        _ = addAction(
            "Stop Server",
            enabled: (busyAction == nil) && !(probe.phase == .stopped && probe.loadedKeys.isEmpty),
            action: #selector(stopServer)
        )

        menu.addItem(.separator())

        // Copy model reference submenu
        let copyItem = NSMenuItem(title: "Copy Model Reference", action: nil, keyEquivalent: "")
        let copySub = NSMenu(title: "Copy Model Reference")
        copySub.autoenablesItems = false
        for p in profiles {
            let mi = NSMenuItem(title: p.modelRef, action: #selector(copyModelRef(_:)), keyEquivalent: "")
            mi.target = self
            mi.representedObject = p.key
            mi.isEnabled = true
            copySub.addItem(mi)
        }
        copyItem.submenu = copySub
        menu.addItem(copyItem)

        // Open log submenu
        let logItem = NSMenuItem(title: "Open Log", action: nil, keyEquivalent: "")
        let logSub = NSMenu(title: "Open Log")
        logSub.autoenablesItems = false
        for p in profiles {
            let mi = NSMenuItem(title: "\(p.shortName): \(p.logFile)", action: #selector(openLog(_:)), keyEquivalent: "")
            mi.target = self
            mi.representedObject = p.key
            mi.isEnabled = true
            logSub.addItem(mi)
        }
        logSub.addItem(.separator())
        let actionLogItem = NSMenuItem(title: "Indicator: indicator-actions.log", action: #selector(openActionLog), keyEquivalent: "")
        actionLogItem.target = self
        logSub.addItem(actionLogItem)
        logItem.submenu = logSub
        menu.addItem(logItem)

        _ = addAction("Open OpenCode", enabled: true, action: #selector(openOpenCode))

        menu.addItem(.separator())

        let loginOn = FileManager.default.fileExists(atPath: loginPlistURL.path)
        _ = addAction("Launch Indicator at Login", enabled: true, action: #selector(toggleLoginItem), state: loginOn ? .on : .off)

        let quit = NSMenuItem(title: "Quit Sushi Indicator", action: #selector(quitApp), keyEquivalent: "q")
        quit.target = self
        menu.addItem(quit)
    }

    // MARK: Actions

    func notify(title: String, body: String, urgent: Bool = false) {
        let content = UNMutableNotificationContent()
        content.title = title
        content.body = body
        if urgent { content.sound = .default }
        let request = UNNotificationRequest(identifier: UUID().uuidString, content: content, trigger: nil)
        UNUserNotificationCenter.current().add(request, withCompletionHandler: nil)
    }

    func userNotificationCenter(
        _ center: UNUserNotificationCenter,
        willPresent notification: UNNotification,
        withCompletionHandler completionHandler: @escaping (UNNotificationPresentationOptions) -> Void
    ) {
        completionHandler([.banner, .sound])
    }

    // Every action result is surfaced: notification + audit log. Failures also raise an alert.
    func performSushiUse(_ arg: String, busyText: String, successNote: String) {
        guard busyAction == nil else { return }
        busyAction = busyText
        applyPresentation()
        logAction("action \(arg)", "started")
        runSushiUse(arg) { [weak self] status, output in
            guard let self = self else { return }
            self.busyAction = nil
            self.startingSince = nil
            self.applyPresentation()
            self.pollNow()
            if status == 0 {
                logAction("action \(arg)", "ok — \(successNote)")
                self.notify(title: "Sushi Indicator", body: successNote)
            } else {
                let lines = output.trimmingCharacters(in: .whitespacesAndNewlines).split(separator: "\n").suffix(8).joined(separator: "\n")
                let detail = lines.isEmpty ? "sushi-use \(arg) exited with status \(status)" : lines
                logAction("action \(arg)", "FAILED: \(detail)")
                self.notify(title: "Sushi action failed", body: detail, urgent: true)
                self.showError(detail)
            }
        }
    }

    @objc func selectProfile(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String,
              let p = profiles.first(where: { $0.key == key }) else { return }
        let verb = (probe.phase == .stopped) ? "Starting" : "Switching to"
        performSushiUse(
            p.switcherArg,
            busyText: "\(verb) \(p.shortName)… (this can take 20–90 s)",
            successNote: "Qwen4 \(p.shortName) server is ready."
        )
    }

    @objc func stopServer() {
        guard busyAction == nil else { return }
        // Destructive step gated behind a native confirmation dialog, Cancel is the default.
        NSApp.activate(ignoringOtherApps: true)
        let alert = NSAlert()
        alert.messageText = "Stop Sushi server?"
        alert.informativeText = "The Qwen4 model will be unloaded and in-flight OpenCode requests will fail until the server is started again."
        alert.alertStyle = .warning
        alert.addButton(withTitle: "Cancel")
        alert.addButton(withTitle: "Stop Server")
        let response = alert.runModal()
        guard response == .alertSecondButtonReturn else {
            logAction("action stop", "cancelled at confirmation dialog")
            return
        }
        performSushiUse("stop", busyText: "Stopping Sushi…", successNote: "Sushi server stopped.")
    }

    @objc func copyModelRef(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String,
              let p = profiles.first(where: { $0.key == key }) else { return }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(p.modelRef, forType: .string)
    }

    @objc func openLog(_ sender: NSMenuItem) {
        guard let key = sender.representedObject as? String,
              let p = profiles.first(where: { $0.key == key }) else { return }
        let logURL = logsDir.appendingPathComponent(p.logFile)
        if FileManager.default.fileExists(atPath: logURL.path) {
            NSWorkspace.shared.open(logURL)
        } else {
            NSWorkspace.shared.open(logsDir)
        }
    }

    @objc func openActionLog() {
        if FileManager.default.fileExists(atPath: actionLogURL.path) {
            NSWorkspace.shared.open(actionLogURL)
        } else {
            NSWorkspace.shared.open(logsDir)
        }
    }

    @objc func openOpenCode() {
        guard FileManager.default.fileExists(atPath: openCodeAppURL.path) else {
            showError("OpenCode.app was not found at \(openCodeAppURL.path)")
            return
        }
        NSWorkspace.shared.openApplication(at: openCodeAppURL, configuration: NSWorkspace.OpenConfiguration()) { _, error in
            if let error = error {
                DispatchQueue.main.async { self.showError("Could not open OpenCode: \(error.localizedDescription)") }
            }
        }
    }

    @objc func toggleLoginItem() {
        let fm = FileManager.default
        if fm.fileExists(atPath: loginPlistURL.path) {
            _ = runProcess("/bin/launchctl", ["bootout", "gui/\(getuid())/local.sushi.indicator"])
            try? fm.removeItem(at: loginPlistURL)
            return
        }
        do {
            try fm.createDirectory(at: loginPlistURL.deletingLastPathComponent(), withIntermediateDirectories: true)
            let plist: [String: Any] = [
                "Label": "local.sushi.indicator",
                "ProgramArguments": ["/usr/bin/open", "-g", "-a", Bundle.main.bundlePath],
                "RunAtLoad": true,
                "LimitLoadToSessionType": "Aqua",
            ]
            let data = try PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0)
            try data.write(to: loginPlistURL)
            _ = runProcess("/bin/launchctl", ["bootstrap", "gui/\(getuid())", loginPlistURL.path])
        } catch {
            showError("Could not enable Launch at Login: \(error.localizedDescription)")
        }
    }

    @objc func quitApp() {
        NSApp.terminate(nil)
    }

    func showError(_ text: String) {
        NSApp.activate(ignoringOtherApps: true)
        let alert = NSAlert()
        alert.messageText = "Sushi Indicator"
        alert.informativeText = text
        alert.alertStyle = .warning
        alert.addButton(withTitle: "OK")
        alert.runModal()
    }
}

// MARK: - Entry point

if CommandLine.arguments.contains("--probe") {
    let p = probeSystem()
    let phase: String
    switch p.phase {
    case .ready: phase = "ready"
    case .starting: phase = "starting"
    case .stopped: phase = "stopped"
    }
    print("phase=\(phase) profile=\(p.profile?.key ?? "-") model=\(p.modelID ?? "-") state=\(p.modelState ?? "-") ctx=\(p.ctx.map(String.init) ?? "-") loaded=\(p.loadedKeys.sorted().joined(separator: ","))")
    print(p.memoryLine)
    exit(0)
}

if CommandLine.arguments.contains("--menu-test") {
    _ = NSApplication.shared
    let d = AppDelegate()
    d.probe = probeSystem()
    let m = NSMenu(title: "test")
    m.autoenablesItems = false
    d.menuNeedsUpdate(m)
    for item in m.items {
        if item.isSeparatorItem {
            print("---")
        } else {
            print("\(item.isEnabled ? "[x]" : "[ ]") \(item.title) state=\(item.state.rawValue)")
            item.submenu?.items.forEach { sub in
                print("      \(sub.isEnabled ? "[x]" : "[ ]") \(sub.title) state=\(sub.state.rawValue)")
            }
        }
    }
    exit(0)
}

let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(.accessory)
app.run()
