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
        default:
            fail("unknown option: '\(arg)' (use --help for usage)", exitCode: 2)
        }
        index += 1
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

private func runGuiWindow(vm: VZVirtualMachine) -> Never {
    MainActor.assumeIsolated {
        let app = NSApplication.shared
        app.setActivationPolicy(.regular)

        let view = VZVirtualMachineView()
        view.capturesSystemKeys = true
        view.virtualMachine = vm

        let window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: guestScreenWidth, height: guestScreenHeight),
            styleMask: [.titled, .closable, .miniaturizable],
            backing: .buffered,
            defer: false
        )
        window.title = "Malix"
        window.contentView = view
        window.center()
        window.makeKeyAndOrderFront(nil)
        app.activate(ignoringOtherApps: true)

        app.run()
    }
    exit(0)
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

    guard VZVirtualMachine.isSupported else {
        fail("Virtualization.framework is not supported on this host")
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

    if options.enableGui {
        runGuiWindow(vm: vm)
    }

    withExtendedLifetime((vm, delegate, signalSources)) {
        dispatchMain()
    }
}

run()
