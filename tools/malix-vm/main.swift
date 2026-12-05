import AppKit
import Darwin
import Dispatch
import Foundation
import Virtualization

// MARK: - Guest Screen

// The scanout geometry: one 1024x768 virtio-gpu framebuffer, shared by the
// device configuration, the AppKit window and --inject's pixel coordinates.
private let guestScreenWidth = 1024
private let guestScreenHeight = 768

// MARK: - Helpers

private func writeStderr(_ message: String) {
    if let data = message.data(using: .utf8) {
        FileHandle.standardError.write(data)
    }
}

private func fail(_ message: String, exitCode: Int32 = 1) -> Never {
    TerminalController.restore()
    writeStderr("malix-vm: error: \(message)\n")
    exit(exitCode)
}

private func printUsage(to handle: FileHandle = .standardOutput) {
    let usage = """
    Usage: malix-vm --kernel <path> [options]

    Native Apple Silicon macOS VM launcher using Virtualization.framework.

    Options:
      --kernel <path>     Path to ARM64 Linux-format kernel Image (required)
      --initrd <path>     Path to initial ramdisk image
      --disk <path>       Path to raw disk image (virtio-blk, read-write)
      --cmdline <str>     Kernel command line (default: "console=hvc0")
      --cpus <n>          Number of vCPUs (default: 2, clamped to host limits)
      --mem <MiB>         Guest memory size in MiB (default: 128)
      --net               Attach a NAT virtio-net device
      --gpu               Attach a virtio-gpu device with a 1024x768 scanout
                          (works in headless mode for automated tests), plus
                          the USB keyboard + pointing input devices
      --gui               Open a native macOS window showing the Malix
                          virtio-gpu framebuffer (implies --gpu; the window
                          sends keyboard and pointer events to the VM; unless
                          --cmdline is given, the kernel command line gains
                          " desktop" so init starts the desktop)
      --inject <file>     Replay <file> as timed input into the VM (implies
                          --gpu; the window stays off screen unless --gui is
                          given, and the VM keeps running when the script
                          ends).  One action per line, # starts a comment:
                            wait <seconds>      pause before the next action
                            key <characters>    type text; \\n Return, \\b
                                                Backspace, \\e Escape, \\t Tab
                            move <x> <y>        pointer position, pixels from
                                                the top-left of the screen
                            down | up | click   the mouse button: the left one,
                                                or the right one when the line
                                                ends in "right"
      --inject-dry-run <file>
                          Parse an --inject script, print one line per action
                          with its absolute time in seconds, and exit without
                          booting a VM
      -h, --help          Show this help message and exit
    """
    if let data = (usage + "\n").data(using: .utf8) {
        handle.write(data)
    }
}

// MARK: - CLI Options

private struct Options {
    var kernelPath: String?
    var initrdPath: String?
    var diskPaths: [String] = []
    var cmdline: String = "console=hvc0"
    var cmdlineUserSpecified = false
    var cpus: Int = 2
    var memoryMiB: UInt64 = 128
    var enableNet: Bool = false
    var enableGpu: Bool = false
    var enableGui: Bool = false
    var injectScriptPath: String?
    var injectDryRunPath: String?
}

private func parseArguments(_ args: [String]) -> Options {
    var options = Options()
    var index = 1

    func requireValue(for flag: String) -> String {
        guard index + 1 < args.count else {
            fail("missing value for \(flag) (use --help for usage)", exitCode: 2)
        }
        index += 1
        return args[index]
    }

    while index < args.count {
        let arg = args[index]
        switch arg {
        case "--help", "-h":
            printUsage(to: .standardOutput)
            exit(0)
        case "--kernel":
            options.kernelPath = requireValue(for: arg)
        case "--initrd":
            options.initrdPath = requireValue(for: arg)
        case "--disk":
            options.diskPaths.append(requireValue(for: arg))
        case "--cmdline":
            options.cmdline = requireValue(for: arg)
            options.cmdlineUserSpecified = true
        case "--cpus":
            let raw = requireValue(for: arg)
            guard let count = Int(raw), count > 0 else {
                fail("invalid value for --cpus: '\(raw)' (expected positive integer)", exitCode: 2)
            }
            options.cpus = count
        case "--mem":
            let raw = requireValue(for: arg)
            guard let mib = UInt64(raw), mib > 0 else {
                fail("invalid value for --mem: '\(raw)' (expected positive integer MiB)", exitCode: 2)
            }
            options.memoryMiB = mib
        case "--net":
            options.enableNet = true
        case "--gpu":
            options.enableGpu = true
        case "--gui":
            options.enableGui = true
            options.enableGpu = true
        case "--inject":
            options.injectScriptPath = requireValue(for: arg)
            options.enableGpu = true   // replay needs the USB input devices
        case "--inject-dry-run":
            options.injectDryRunPath = requireValue(for: arg)
        default:
            fail("unknown option: '\(arg)' (use --help for usage)", exitCode: 2)
        }
        index += 1
    }

    if options.injectScriptPath != nil, options.injectDryRunPath != nil {
        fail("--inject and --inject-dry-run cannot be combined", exitCode: 2)
    }

    // --gui asks the guest for the desktop: init reads /proc/cmdline and
    // starts it when it finds the token.  A user-supplied command line is
    // left alone.  Flag order does not matter, hence the post-parse append.
    if options.enableGui && !options.cmdlineUserSpecified {
        options.cmdline += " desktop"
    }

    return options
}

private func validateFileURL(path: String, label: String) -> URL {
    let url = URL(fileURLWithPath: path)
    var isDir: ObjCBool = false
    guard FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir) else {
        fail("\(label) not found: \(path)")
    }
    guard !isDir.boolValue else {
        fail("\(label) is a directory, expected a file: \(path)")
    }
    return url
}

// MARK: - Input Injection

// One parsed line of an --inject script.  `time` is absolute: seconds from
// the start of the replay, accumulated over the preceding `wait` actions.
private struct InjectAction {
    enum Kind {
        case wait(seconds: Double)
        case key(text: String)             // escapes already decoded
        case move(x: Double, y: Double)    // guest screen pixels, top-left origin
        case mouseDown(button: Int)       // 1 left, 2 right
        case mouseUp(button: Int)
        case click(button: Int)
    }

    let time: Double
    let kind: Kind

    // One stable line for --inject-dry-run: the absolute time plus the action
    // as it will be performed (escapes re-encoded so the output stays one
    // line).  A wait prints the clock after its pause, which is when the
    // actions behind it fire.
    var dryRunLine: String {
        let clock = String(format: "%.3f", time)
        switch kind {
        case .wait(let seconds):
            return "\(clock) wait \(String(format: "%.3f", seconds))"
        case .key(let text):
            return "\(clock) key \(escapeKeyText(text))"
        case .move(let x, let y):
            return "\(clock) move \(injectNumberText(x)) \(injectNumberText(y))"
        case .mouseDown(let button):
            return "\(clock) down\(injectButtonText(button))"
        case .mouseUp(let button):
            return "\(clock) up\(injectButtonText(button))"
        case .click(let button):
            return "\(clock) click\(injectButtonText(button))"
        }
    }
}

// The button as a script line spells it: nothing for the left one
private func injectButtonText(_ button: Int) -> String {
    button == 2 ? " right" : ""
}

private func injectNumberText(_ value: Double) -> String {
    value == value.rounded() ? String(Int(value)) : String(format: "%g", value)
}

private func injectError(_ path: String, _ lineNo: Int, _ why: String) -> Never {
    fail("\(path):\(lineNo): \(why)", exitCode: 2)
}

// The `key` action takes literal text with the escapes \n (Return), \b
// (Backspace), \e (Escape), \t (Tab) and \\ (a literal backslash).
private func decodeKeyEscapes(_ text: String, path: String, lineNo: Int) -> String {
    var decoded = ""
    let chars = Array(text)
    var i = 0
    while i < chars.count {
        if chars[i] != "\\" {
            decoded.append(chars[i])
            i += 1
            continue
        }
        guard i + 1 < chars.count else {
            injectError(path, lineNo, "trailing '\\' (supported escapes: \\n \\b \\e \\t \\\\)")
        }
        switch chars[i + 1] {
        case "n": decoded.append("\n")
        case "b": decoded.append("\u{7F}")   // Backspace, as a real key event reports it
        case "e": decoded.append("\u{1B}")
        case "t": decoded.append("\t")
        case "\\": decoded.append("\\")
        default:
            injectError(path, lineNo, "unknown escape '\\\(chars[i + 1])' (supported: \\n \\b \\e \\t \\\\)")
        }
        i += 2
    }
    return decoded
}

private func escapeKeyText(_ text: String) -> String {
    var encoded = ""
    for ch in text {
        switch ch {
        case "\n": encoded += "\\n"
        case "\u{7F}": encoded += "\\b"
        case "\u{1B}": encoded += "\\e"
        case "\t": encoded += "\\t"
        case "\\": encoded += "\\\\"
        default: encoded.append(ch)
        }
    }
    return encoded
}

// macOS virtual key codes (kVK_ANSI) for a US keyboard, so that each typed
// character becomes the right USB HID usage code on the VM's keyboard instead
// of "whatever key code 0 is".
private let unshiftedVirtualKeyCodes: [Character: UInt16] = [
    "a": 0x00, "s": 0x01, "d": 0x02, "f": 0x03, "h": 0x04, "g": 0x05,
    "z": 0x06, "x": 0x07, "c": 0x08, "v": 0x09, "b": 0x0B, "q": 0x0C,
    "w": 0x0D, "e": 0x0E, "r": 0x0F, "y": 0x10, "t": 0x11, "1": 0x12,
    "2": 0x13, "3": 0x14, "4": 0x15, "6": 0x16, "5": 0x17, "=": 0x18,
    "9": 0x19, "7": 0x1A, "-": 0x1B, "8": 0x1C, "0": 0x1D, "]": 0x1E,
    "o": 0x1F, "u": 0x20, "[": 0x21, "i": 0x22, "p": 0x23, "\n": 0x24,
    "l": 0x25, "j": 0x26, "'": 0x27, "k": 0x28, ";": 0x29, "\\": 0x2A,
    ",": 0x2B, "/": 0x2C, "n": 0x2D, "m": 0x2E, ".": 0x2F, "\t": 0x30,
    " ": 0x31, "`": 0x32, "\u{7F}": 0x33, "\u{1B}": 0x35,
]

private let shiftedVirtualKeyCodes: [Character: UInt16] = [
    "!": 0x12, "@": 0x13, "#": 0x14, "$": 0x15, "%": 0x17, "^": 0x16,
    "&": 0x1A, "*": 0x1C, "(": 0x19, ")": 0x1D, "_": 0x1B, "+": 0x18,
    "{": 0x21, "}": 0x1E, "|": 0x2A, ":": 0x29, "\"": 0x27, "<": 0x2B,
    ">": 0x2F, "?": 0x2C, "~": 0x32,
]

// Which physical key (and shift state) types `character`, or nil when there
// is no key for it on the mapped keyboard.
private func keyPlan(for character: Character) -> (keyCode: UInt16, needsShift: Bool)? {
    if let code = unshiftedVirtualKeyCodes[character] {
        return (code, false)
    }
    if let code = shiftedVirtualKeyCodes[character] {
        return (code, true)
    }
    if character.isASCII, character.isLetter,
       let lower = character.lowercased().first,
       let code = unshiftedVirtualKeyCodes[lower] {
        return (code, true)
    }
    return nil
}

private func parseInjectScript(at path: String) -> [InjectAction] {
    guard let data = FileManager.default.contents(atPath: path) else {
        fail("inject script not found: \(path)")
    }
    let text = String(decoding: data, as: UTF8.self)

    var actions: [InjectAction] = []
    var time: Double = 0

    for (offset, rawLine) in text.split(separator: "\n", omittingEmptySubsequences: false).enumerated() {
        let lineNo = offset + 1
        var line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)

        // "#" starts a comment: strip it and everything after it.
        if let hash = line.firstIndex(of: "#") {
            line = String(line[line.startIndex..<hash]).trimmingCharacters(in: .whitespaces)
        }
        if line.isEmpty { continue }

        // Everything after the first space is the command's argument; for
        // `key` that argument is typed verbatim, spaces included.
        let parts = line.split(separator: " ", maxSplits: 1)
        let command = String(parts[0])
        let argument = parts.count > 1 ? String(parts[1]) : ""

        switch command {
        case "wait":
            guard let seconds = Double(argument), seconds.isFinite, seconds >= 0 else {
                injectError(path, lineNo, "invalid wait duration '\(argument)' (expected non-negative seconds)")
            }
            time += seconds
            actions.append(InjectAction(time: time, kind: .wait(seconds: seconds)))
        case "key":
            guard !argument.isEmpty else {
                injectError(path, lineNo, "key needs characters (e.g. 'key ls -l\\n')")
            }
            let decoded = decodeKeyEscapes(argument, path: path, lineNo: lineNo)
            for ch in decoded where keyPlan(for: ch) == nil {
                injectError(path, lineNo, "cannot type '\(ch)' (no key for it on the mapped US keyboard)")
            }
            actions.append(InjectAction(time: time, kind: .key(text: decoded)))
        case "move":
            let coords = argument.split(separator: " ").map(String.init)
            guard coords.count == 2,
                  let x = Double(coords[0]), let y = Double(coords[1]),
                  x.isFinite, y.isFinite,
                  x >= 0, y >= 0,
                  x < Double(guestScreenWidth), y < Double(guestScreenHeight)
            else {
                injectError(path, lineNo, "invalid move '\(argument)' (expected 'move <x> <y>' within 0..<\(guestScreenWidth), 0..<\(guestScreenHeight))")
            }
            actions.append(InjectAction(time: time, kind: .move(x: x, y: y)))
        case "down", "up", "click":
            // the left button unless the line names the right one
            let button: Int
            switch argument {
            case "", "left":
                button = 1
            case "right":
                button = 2
            default:
                injectError(path, lineNo, "unknown button '\(argument)' (expected left or right)")
            }
            switch command {
            case "down":
                actions.append(InjectAction(time: time, kind: .mouseDown(button: button)))
            case "up":
                actions.append(InjectAction(time: time, kind: .mouseUp(button: button)))
            default:
                actions.append(InjectAction(time: time, kind: .click(button: button)))
            }
        default:
            injectError(path, lineNo, "unknown action '\(command)' (expected wait, key, move, down, up or click)")
        }
    }

    return actions
}

// --inject-dry-run: parse the script and echo the schedule without booting a
// VM, so the parser and its timing arithmetic can be pinned by unit tests.
private func dryRunInjectScript(at path: String) {
    for action in parseInjectScript(at: path) {
        print(action.dryRunLine)
    }
}

// MARK: - Terminal Raw Mode

private enum TerminalController {
    private nonisolated(unsafe) static var originalTermios = termios()
    private nonisolated(unsafe) static var isRawMode = false

    static func enableRawMode() {
        guard isatty(STDIN_FILENO) != 0 else { return }
        var current = termios()
        guard tcgetattr(STDIN_FILENO, &current) == 0 else { return }

        originalTermios = current
        var raw = current
        cfmakeraw(&raw)

        if tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0 {
            isRawMode = true
            atexit {
                TerminalController.restore()
            }
        }
    }

    static func restore() {
        guard isRawMode else { return }
        var saved = originalTermios
        _ = tcsetattr(STDIN_FILENO, TCSANOW, &saved)
        isRawMode = false
    }
}

// MARK: - VM Delegate

private final class VMDelegate: NSObject, VZVirtualMachineDelegate {
    func guestDidStop(_ virtualMachine: VZVirtualMachine) {
        TerminalController.restore()
        exit(0)
    }

    func virtualMachine(_ virtualMachine: VZVirtualMachine, didStopWithError error: Error) {
        TerminalController.restore()
        writeStderr("malix-vm: VM stopped with error: \(error.localizedDescription)\n")
        exit(1)
    }
}

// MARK: - VM Configuration

private func buildConfiguration(from options: Options) throws -> VZVirtualMachineConfiguration {
    guard let kernelPath = options.kernelPath else {
        printUsage(to: .standardError)
        fail("missing required --kernel <path> option", exitCode: 2)
    }

    let kernelURL = validateFileURL(path: kernelPath, label: "kernel image")

    let bootLoader = VZLinuxBootLoader(kernelURL: kernelURL)
    bootLoader.commandLine = options.cmdline

    if let initrdPath = options.initrdPath {
        bootLoader.initialRamdiskURL = validateFileURL(path: initrdPath, label: "initrd image")
    }

    let config = VZVirtualMachineConfiguration()
    config.bootLoader = bootLoader
    config.platform = VZGenericPlatformConfiguration()

    let minCPUs = VZVirtualMachineConfiguration.minimumAllowedCPUCount
    let maxCPUs = VZVirtualMachineConfiguration.maximumAllowedCPUCount
    config.cpuCount = min(max(options.cpus, minCPUs), maxCPUs)

    let minMem = VZVirtualMachineConfiguration.minimumAllowedMemorySize
    let maxMem = VZVirtualMachineConfiguration.maximumAllowedMemorySize
    let (requestedBytes, overflow) = options.memoryMiB.multipliedReportingOverflow(by: 1024 * 1024)
    let clampedBytes = overflow ? maxMem : min(max(requestedBytes, minMem), maxMem)
    config.memorySize = clampedBytes

    // Virtio console serial port wired to stdin/stdout.
    let serialPort = VZVirtioConsoleDeviceSerialPortConfiguration()
    serialPort.attachment = VZFileHandleSerialPortAttachment(
        fileHandleForReading: FileHandle.standardInput,
        fileHandleForWriting: FileHandle.standardOutput
    )
    config.serialPorts = [serialPort]

    // Virtio entropy source.
    let entropyDevice: VZEntropyDeviceConfiguration = VZVirtioEntropyDeviceConfiguration()
    config.entropyDevices = [entropyDevice]

    // Optional virtio-gpu graphics device (1024x768 scanout; works headless too).
    if options.enableGpu {
        let scanout = VZVirtioGraphicsScanoutConfiguration(
            widthInPixels: guestScreenWidth,
            heightInPixels: guestScreenHeight
        )
        let graphicsDevice = VZVirtioGraphicsDeviceConfiguration()
        graphicsDevice.scanouts = [scanout]
        config.graphicsDevices = [graphicsDevice]
    }

    // Optional virtio-blk disk image(s).
    var storageDevices: [VZStorageDeviceConfiguration] = []
    for diskPath in options.diskPaths {
        let diskURL = validateFileURL(path: diskPath, label: "disk image")
        let attachment = try VZDiskImageStorageDeviceAttachment(url: diskURL, readOnly: false)
        storageDevices.append(VZVirtioBlockDeviceConfiguration(attachment: attachment))
    }
    config.storageDevices = storageDevices

    // Optional NAT virtio-net interface.
    if options.enableNet {
        let networkDevice = VZVirtioNetworkDeviceConfiguration()
        networkDevice.attachment = VZNATNetworkDeviceAttachment()
        config.networkDevices = [networkDevice]
    }

    // USB keyboard + pointing device: VZVirtualMachineView drives them in
    // --gui mode.  They are attached with --gpu too, so headless runs see
    // the same USB devices the guest's USB host controller driver enumerates.
    if options.enableGpu {
        config.keyboards = [VZUSBKeyboardConfiguration()]
        config.pointingDevices = [VZUSBScreenCoordinatePointingDeviceConfiguration()]
    }

    try config.validate()
    return config
}

// MARK: - GUI Window

// One AppKit window around the scanout: visible for --gui, kept off screen
// for --inject, whose synthesized events still need a view living in a
// window to be delivered through.
private func runAppWindow(vm: VZVirtualMachine, options: Options, injectActions: [InjectAction]) -> Never {
    MainActor.assumeIsolated {
        let app = NSApplication.shared
        app.setActivationPolicy(options.enableGui ? .regular : .accessory)

        let view = VZVirtualMachineView()
        view.capturesSystemKeys = options.enableGui
        view.virtualMachine = vm

        let window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: guestScreenWidth, height: guestScreenHeight),
            styleMask: [.titled, .closable, .miniaturizable],
            backing: .buffered,
            defer: false
        )
        window.title = "Malix"
        window.contentView = view

        if options.enableGui {
            window.center()
            window.makeKeyAndOrderFront(nil)
            app.activate(ignoringOtherApps: true)
        }

        if !injectActions.isEmpty {
            startInputReplay(view: view, window: window, actions: injectActions)
        }

        app.run()
    }
    exit(0)
}

// MARK: - Input Replay

private final class InputReplayState {
    var mouseLocation: NSPoint = .zero    // view coordinates
    var mouseDownButton = 0               // 0 none, 1 left, 2 right
}

// Deliver the parsed --inject actions the way a user's input arrives: AppKit
// events handed straight to VZVirtualMachineView, which turns keyDown /
// mouseDown / ... into USB HID reports for the VM's keyboard and pointer.
// The actions run on the main queue at their absolute times; when the script
// ends the VM keeps running as a normal headless guest.
// The replay's timers, kept for the life of the process: a dispatch source
// must not be released while it is still armed.
private var replayTimers: [DispatchSourceTimer] = []

private func startInputReplay(view: VZVirtualMachineView, window: NSWindow, actions: [InjectAction]) {
    guard !actions.isEmpty else { return }

    let state = InputReplayState()
    state.mouseLocation = NSPoint(x: view.bounds.midX, y: view.bounds.midY)

    writeStderr("malix-vm: replaying \(actions.count) input action(s)\n")
    let start = DispatchTime.now()
    // One timer per action.  asyncAfter does the same job, but the system
    // grants a timer a leeway of a twentieth of how far ahead it was armed,
    // and every action here is armed at once at the start: a replay ran that
    // far behind its script, 3 s late into a minute.  A leeway of a
    // millisecond keeps the schedule.
    for action in actions {
        let timer = DispatchSource.makeTimerSource(queue: .main)
        timer.schedule(deadline: start + action.time, repeating: .never, leeway: .milliseconds(1))
        timer.setEventHandler {
            perform(action, view: view, window: window, state: state)
            timer.cancel()
        }
        timer.resume()
        replayTimers.append(timer)
    }
}

private func perform(_ action: InjectAction, view: VZVirtualMachineView, window: NSWindow, state: InputReplayState) {
    switch action.kind {
    case .wait:
        break   // pacing only; nothing to deliver
    case .key(let text):
        for character in text {
            typeCharacter(character, view: view, window: window)
        }
    case .move(let x, let y):
        state.mouseLocation = viewLocation(x: x, y: y, in: view)
        let down = state.mouseDownButton
        let right = down == 2
        let dragged: NSEvent.EventType = right ? .rightMouseDragged : .leftMouseDragged
        let event = right
            ? rightPointerEvent(dragged, at: state.mouseLocation)
            : mouseEvent(down != 0 ? dragged : .mouseMoved, at: state.mouseLocation,
                         clickCount: 0, pressure: 0, window: window)
        guard let event else { return }
        if down == 0 {
            view.mouseMoved(with: event)
        } else if right {
            view.rightMouseDragged(with: event)
        } else {
            view.mouseDragged(with: event)
        }
    case .mouseDown(let button):
        state.mouseDownButton = button
        sendMouseButton(button == 2 ? .rightMouseDown : .leftMouseDown,
                        at: state.mouseLocation, view: view, window: window)
    case .mouseUp(let button):
        state.mouseDownButton = 0
        sendMouseButton(button == 2 ? .rightMouseUp : .leftMouseUp,
                        at: state.mouseLocation, view: view, window: window)
    case .click(let button):
        // A click is one action: button down then up in the same turn.
        state.mouseDownButton = button
        sendMouseButton(button == 2 ? .rightMouseDown : .leftMouseDown,
                        at: state.mouseLocation, view: view, window: window)
        state.mouseDownButton = 0
        sendMouseButton(button == 2 ? .rightMouseUp : .leftMouseUp,
                        at: state.mouseLocation, view: view, window: window)
    }
}

private func typeCharacter(_ character: Character, view: VZVirtualMachineView, window: NSWindow) {
    guard let plan = keyPlan(for: character) else { return }   // parser rejects unknown characters
    let modifiers: NSEvent.ModifierFlags = plan.needsShift ? .shift : []

    if plan.needsShift {
        // kVK_Shift, so the guest sees the modifier the way a real keyboard
        // reports it: its own down/up around the character.
        sendKeyEvent(.keyDown, keyCode: 0x38, characters: "", ignoringModifiers: "",
                     modifiers: .shift, view: view, window: window)
    }
    sendKeyEvent(.keyDown, keyCode: plan.keyCode,
                 characters: eventText(for: character),
                 ignoringModifiers: unshiftedText(for: character),
                 modifiers: modifiers, view: view, window: window)
    sendKeyEvent(.keyUp, keyCode: plan.keyCode,
                 characters: eventText(for: character),
                 ignoringModifiers: unshiftedText(for: character),
                 modifiers: modifiers, view: view, window: window)
    if plan.needsShift {
        sendKeyEvent(.keyUp, keyCode: 0x38, characters: "", ignoringModifiers: "",
                     modifiers: [], view: view, window: window)
    }
}

// What a real key event carries in `characters`: Return reports "\r", the
// rest report themselves.  The key code stays the routing signal; these only
// keep the event faithful.
private func eventText(for character: Character) -> String {
    character == "\n" ? "\r" : String(character)
}

private func unshiftedText(for character: Character) -> String {
    if let lower = character.lowercased().first, lower != character {
        return String(lower)
    }
    return String(character)
}

private func sendKeyEvent(_ type: NSEvent.EventType, keyCode: UInt16, characters: String,
                          ignoringModifiers: String, modifiers: NSEvent.ModifierFlags,
                          view: VZVirtualMachineView, window: NSWindow) {
    let event = NSEvent.keyEvent(
        with: type,
        location: .zero,
        modifierFlags: modifiers,
        timestamp: ProcessInfo.processInfo.systemUptime,
        windowNumber: window.windowNumber,
        context: nil,
        characters: characters,
        charactersIgnoringModifiers: ignoringModifiers,
        isARepeat: false,
        keyCode: keyCode
    )
    guard let event else {
        writeStderr("malix-vm: warning: could not synthesize a \(type) event\n")
        return
    }
    if type == .keyDown {
        view.keyDown(with: event)
    } else {
        view.keyUp(with: event)
    }
}

// The script's pixels count from the top-left corner of the guest screen;
// NSView coordinates count from the bottom-left unless the view is flipped.
private func viewLocation(x: Double, y: Double, in view: NSView) -> NSPoint {
    let point = NSPoint(x: CGFloat(x), y: CGFloat(y))
    guard !view.isFlipped else { return point }
    return NSPoint(x: point.x, y: max(0, view.bounds.height - point.y))
}

private func mouseEvent(_ type: NSEvent.EventType, at location: NSPoint,
                        clickCount: Int, pressure: Float, window: NSWindow) -> NSEvent? {
    NSEvent.mouseEvent(
        with: type,
        location: location,
        modifierFlags: [],
        timestamp: ProcessInfo.processInfo.systemUptime,
        windowNumber: window.windowNumber,
        context: nil,
        eventNumber: 0,
        clickCount: clickCount,
        pressure: pressure
    )
}

// NSEvent.mouseEvent makes every event a left-button one, whatever its type:
// the button number comes out 0, and the view goes by that number (a drag
// made that way while the right button is held comes out as a left one).  An
// event built from a CGEvent keeps its button.  It has no window, so its
// location counts from the bottom-left corner of the main display; the view
// reads that location as its own point either way, so the point is given to
// it as is.
private func rightPointerEvent(_ type: NSEvent.EventType, at location: NSPoint) -> NSEvent? {
    let mainHeight = NSScreen.screens.first?.frame.height ?? 0
    let point = CGPoint(x: location.x, y: mainHeight - location.y)
    let cgType: CGEventType
    switch type {
    case .rightMouseDown:
        cgType = .rightMouseDown
    case .rightMouseUp:
        cgType = .rightMouseUp
    default:
        cgType = .rightMouseDragged
    }
    guard let cg = CGEvent(mouseEventSource: nil, mouseType: cgType,
                           mouseCursorPosition: point, mouseButton: .right) else {
        return nil
    }
    return NSEvent(cgEvent: cg)
}

private func sendMouseButton(_ type: NSEvent.EventType, at location: NSPoint,
                             view: VZVirtualMachineView, window: NSWindow) {
    let left = type == .leftMouseDown || type == .leftMouseUp
    let isDown = type == .leftMouseDown || type == .rightMouseDown
    let event = left
        ? mouseEvent(type, at: location, clickCount: 1, pressure: isDown ? 1.0 : 0.0, window: window)
        : rightPointerEvent(type, at: location)
    guard let event else {
        writeStderr("malix-vm: warning: could not synthesize a \(type) event\n")
        return
    }
    if left {
        if isDown {
            view.mouseDown(with: event)
        } else {
            view.mouseUp(with: event)
        }
    } else if isDown {
        view.rightMouseDown(with: event)
    } else {
        view.rightMouseUp(with: event)
    }
}

// MARK: - Signal Handling

private func installSignalHandlers(for vm: VZVirtualMachine) -> [DispatchSourceSignal] {
    var sources: [DispatchSourceSignal] = []
    var stopping = false

    for sig in [SIGINT, SIGTERM] {
        signal(sig, SIG_IGN)
        let source = DispatchSource.makeSignalSource(signal: sig, queue: .main)
        source.setEventHandler {
            TerminalController.restore()
            let exitCode = Int32(128 + sig)
            if stopping || !vm.canStop {
                exit(exitCode)
            }
            stopping = true
            vm.stop { _ in
                TerminalController.restore()
                exit(exitCode)
            }
        }
        source.resume()
        sources.append(source)
    }

    return sources
}

// MARK: - Main Entry Point

private func run() -> Never {
    let options = parseArguments(CommandLine.arguments)

    // --inject-dry-run never boots a VM: parse, print the schedule, exit.
    // It runs before any VM setup so it works as a pure parser unit test.
    if let dryRunPath = options.injectDryRunPath {
        dryRunInjectScript(at: dryRunPath)
        exit(0)
    }

    guard VZVirtualMachine.isSupported else {
        fail("Virtualization.framework is not supported on this host")
    }

    // Parse before the VM starts, so a bad script fails fast with exit code 2.
    var injectActions: [InjectAction] = []
    if let injectPath = options.injectScriptPath {
        injectActions = parseInjectScript(at: injectPath)
    }

    let configuration: VZVirtualMachineConfiguration
    do {
        configuration = try buildConfiguration(from: options)
    } catch {
        fail("failed to configure VM: \(error.localizedDescription)")
    }

    let vm = VZVirtualMachine(configuration: configuration, queue: .main)
    let delegate = VMDelegate()
    vm.delegate = delegate

    let signalSources = installSignalHandlers(for: vm)

    TerminalController.enableRawMode()

    vm.start { result in
        switch result {
        case .success:
            break
        case .failure(let error):
            fail("failed to start VM: \(error.localizedDescription)")
        }
    }

    if options.enableGui || options.injectScriptPath != nil {
        runAppWindow(vm: vm, options: options, injectActions: injectActions)
    }

    withExtendedLifetime((vm, delegate, signalSources)) {
        dispatchMain()
    }
}

run()
