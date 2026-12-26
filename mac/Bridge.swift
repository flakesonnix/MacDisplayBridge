import AppKit
import Darwin
import Foundation

private let maxDimension = 4096
private let wireMagic = Data("MDBWAY1\n".utf8)

// After the guest's greeting, both streams use four little-endian UInt32s:
// message type, window ID, then two values specific to the message.
// Only guest frame and title messages carry bytes after the header.
private enum GuestMessage: UInt32 {
    case open = 1, frame, title, destroy
}

private enum MacMessage: UInt32 {
    case resize = 101, close, motion, buttonDown, buttonUp, leave, focus, key, scroll
}

private struct BridgeError: LocalizedError {
    let message: String
    var errorDescription: String? { message }

    init(_ message: String) {
        self.message = message
    }
}

private let usage = """
Usage: macdisplay-wayland DESTINATION [REMOTE_EXECUTABLE [ARGS...]]
       macdisplay-wayland --exec PROGRAM [ARGS...]

DESTINATION is an SSH host alias or user@host. The default remote command is
macdisplay-wayland, and its default socket is wayland-mac.
--exec runs a local transport command instead of SSH.
MDB_SSH_OPTIONS may hold extra ssh(1) options, e.g. "-F cfg -p 2222".
"""

private func shellQuote(_ argument: String) -> String {
    "'" + argument.replacingOccurrences(of: "'", with: "'\\''") + "'"
}

private func transport(_ arguments: [String]) throws -> (URL, [String]) {
    guard let first = arguments.first else { throw BridgeError(usage) }
    if first == "--exec" {
        guard arguments.count >= 2 else { throw BridgeError(usage) }
        return (URL(fileURLWithPath: "/usr/bin/env"), Array(arguments.dropFirst()))
    }
    guard !first.hasPrefix("-"), !first.isEmpty else { throw BridgeError(usage) }
    let remote = arguments.count == 1 ? ["macdisplay-wayland"] : Array(arguments.dropFirst())
    // MDB_SSH_OPTIONS: extra whitespace-separated ssh(1) options, e.g. "-F cfg -p 2222".
    let extra = ProcessInfo.processInfo.environment["MDB_SSH_OPTIONS"]?
        .split(whereSeparator: \.isWhitespace).map(String.init) ?? []
    return (URL(fileURLWithPath: "/usr/bin/ssh"), ["-T", "-x"] + extra + ["--", first, remote.map(shellQuote).joined(separator: " ")])
}

private struct Header {
    let kind: UInt32
    let id: UInt32
    let a: UInt32
    let b: UInt32

    init(_ bytes: Data) {
        (kind, id, a, b) = bytes.withUnsafeBytes { bytes in
            (
                UInt32(littleEndian: bytes.loadUnaligned(fromByteOffset: 0, as: UInt32.self)),
                UInt32(littleEndian: bytes.loadUnaligned(fromByteOffset: 4, as: UInt32.self)),
                UInt32(littleEndian: bytes.loadUnaligned(fromByteOffset: 8, as: UInt32.self)),
                UInt32(littleEndian: bytes.loadUnaligned(fromByteOffset: 12, as: UInt32.self))
            )
        }
    }
}

private func readExactly(_ count: Int, from handle: FileHandle) throws -> Data? {
    var data = Data()
    while data.count < count {
        // Bound each FileHandle read's temporary allocation even for large frames.
        let chunk = try handle.read(upToCount: min(count - data.count, 1 << 20))
        guard let chunk, !chunk.isEmpty else {
            if data.isEmpty { return nil }
            throw BridgeError("The guest disconnected during a message.")
        }
        data.append(chunk)
    }
    return data
}

private func readPayload(_ count: Int, from handle: FileHandle) throws -> Data {
    if count == 0 { return Data() }
    guard let data = try readExactly(count, from: handle) else {
        throw BridgeError("The guest disconnected before its message payload.")
    }
    return data
}

private enum WindowUpdate {
    case open(Int, Int)
    case frame(CGImage)
    case title(String)
    case destroy

    init(_ header: Header, from handle: FileHandle) throws {
        guard header.id != 0, let kind = GuestMessage(rawValue: header.kind) else {
            throw BridgeError("The guest sent an invalid message header.")
        }
        let width = Int(header.a)
        let height = Int(header.b)
        switch kind {
        case .open, .frame:
            guard (1...maxDimension).contains(width), (1...maxDimension).contains(height) else {
                throw BridgeError("The guest sent dimensions outside 1–\(maxDimension).")
            }
            if kind == .open {
                self = .open(width, height)
                return
            }

            let bytes = try readPayload(width * height * 4, from: handle)
            let bitmap = CGBitmapInfo.byteOrder32Little.union(
                CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedFirst.rawValue)
            )
            guard let provider = CGDataProvider(data: bytes as CFData),
                  let image = CGImage(
                    width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32,
                    bytesPerRow: width * 4, space: CGColorSpaceCreateDeviceRGB(),
                    bitmapInfo: bitmap, provider: provider, decode: nil,
                    shouldInterpolate: false, intent: .defaultIntent
                  ) else {
                throw BridgeError("Could not display the guest's pixel buffer.")
            }
            self = .frame(image)
        case .title:
            guard width <= 4096, height == 0 else {
                throw BridgeError("The guest sent an invalid window title.")
            }
            self = .title(String(decoding: try readPayload(width, from: handle), as: UTF8.self))
        case .destroy:
            guard width == 0, height == 0 else {
                throw BridgeError("The guest sent an invalid destroy message.")
            }
            self = .destroy
        }
    }
}

private final class Bridge: NSObject, NSApplicationDelegate {
    private let process = Process()
    private let input = Pipe()
    private let output = Pipe()
    private let writer = DispatchQueue(label: "macdisplay.wayland.input")
    private var pendingWrites = 0
    private var windows: [UInt32: GuestWindow] = [:]

    init(executable: URL, arguments: [String]) {
        super.init()
        process.executableURL = executable
        process.arguments = arguments
        process.standardInput = input
        process.standardOutput = output
        process.standardError = FileHandle.standardError
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        do {
            try process.run()
        } catch {
            finish(error.localizedDescription, status: 1)
        }

        DispatchQueue.global(qos: .userInitiated).async {
            do {
                try self.readGuest()
            } catch {
                DispatchQueue.main.async {
                    self.finish(error.localizedDescription, status: 1)
                }
            }
        }
    }

    func applicationWillTerminate(_ notification: Notification) {
        stopTransport()
    }

    func send(_ kind: MacMessage, id: UInt32, _ a: UInt32 = 0, _ b: UInt32 = 0) {
        guard pendingWrites < 1024 else { finish("The guest stopped reading input.", status: 1) }
        pendingWrites += 1
        let message = [kind.rawValue, id, a, b].map(\.littleEndian).withUnsafeBytes { Data($0) }
        writer.async {
            do {
                try self.input.fileHandleForWriting.write(contentsOf: message)
            } catch {
                DispatchQueue.main.async { self.finish("Could not send input to the guest: \(error.localizedDescription)", status: 1) }
            }
            DispatchQueue.main.async { self.pendingWrites -= 1 }
        }
    }

    private func readGuest() throws {
        let handle = output.fileHandleForReading
        guard try readExactly(wireMagic.count, from: handle) == wireMagic else {
            throw BridgeError("No compatible Wayland bridge handshake. Check the remote command and its stderr.")
        }
        while let bytes = try readExactly(16, from: handle) {
            let header = Header(bytes)
            let update = try WindowUpdate(header, from: handle)
            try DispatchQueue.main.sync { try self.apply(update, to: header.id) }
        }
        process.waitUntilExit()
        let status = process.terminationReason == .exit ? process.terminationStatus : 1
        DispatchQueue.main.async {
            self.finish(status == 0 ? nil : "The transport exited with status \(status).", status: status)
        }
    }

    private func apply(_ update: WindowUpdate, to id: UInt32) throws {
        if case let .open(width, height) = update {
            guard windows[id] == nil else { throw BridgeError("The guest reused a live window ID.") }
            let guest = GuestWindow(id: id, width: width, height: height, bridge: self)
            windows[id] = guest
            guest.show()
            return
        }
        guard let guest = windows[id] else { throw BridgeError("The guest updated an unknown window.") }
        switch update {
        case .frame(let image):
            guest.showFrame(image)
        case .title(let title):
            guest.window.title = title
        case .destroy:
            guest.destroy()
            windows[id] = nil
        case .open:
            break
        }
    }

    private func stopTransport() {
        if process.isRunning { process.terminate() }
    }

    private func finish(_ message: String?, status: Int32) -> Never {
        if let message { fputs("macdisplay-wayland: \(message)\n", stderr) }
        stopTransport()
        Darwin.exit(status)
    }
}

private final class GuestWindow: NSObject, NSWindowDelegate {
    let window: NSWindow
    private let id: UInt32
    private let surface: SurfaceView
    private weak var bridge: Bridge?

    init(id: UInt32, width: Int, height: Int, bridge: Bridge) {
        self.id = id
        self.bridge = bridge
        let rect = NSRect(x: 0, y: 0, width: width, height: height)
        surface = SurfaceView(frame: rect)
        window = NSWindow(
            contentRect: rect, styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered, defer: false
        )
        super.init()
        window.contentView = surface
        window.isReleasedWhenClosed = false
        window.title = "Wayland Application"
        window.acceptsMouseMovedEvents = true
        surface.send = { [weak bridge] kind, a, b in bridge?.send(kind, id: id, a, b) }
        window.delegate = self
    }

    func show() {
        if let front = NSApp.keyWindow {
            window.setFrameTopLeftPoint(NSPoint(x: front.frame.minX + 24, y: front.frame.maxY - 24))
        } else {
            window.center()
        }
        window.makeFirstResponder(surface)
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    func showFrame(_ image: CGImage) {
        surface.image = image
        surface.needsDisplay = true
    }

    func destroy() {
        window.delegate = nil
        window.close()
    }

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        bridge?.send(.close, id: id)
        return false
    }

    func windowDidResize(_ notification: Notification) {
        let size = surface.bounds.size
        let width = UInt32(min(max(1, size.width.rounded()), CGFloat(maxDimension)))
        let height = UInt32(min(max(1, size.height.rounded()), CGFloat(maxDimension)))
        bridge?.send(.resize, id: id, width, height)
    }

    func windowDidBecomeKey(_ notification: Notification) {
        bridge?.send(.focus, id: id, 1)
        surface.syncModifiers()
    }

    func windowDidResignKey(_ notification: Notification) {
        surface.releaseInput()
        bridge?.send(.focus, id: id)
    }
}

private final class SurfaceView: NSView {
    var image: CGImage?
    var send: ((MacMessage, UInt32, UInt32) -> Void)?
    private var tracking: NSTrackingArea?
    private var modifiers: Set<UInt16> = []
    private var buttons: Set<UInt32> = []

    // macOS ANSI virtual key codes to Linux evdev codes.
    private static let keys: [UInt16: UInt32] = [
        0: 30, 1: 31, 2: 32, 3: 33, 4: 35, 5: 34, 6: 44, 7: 45, 8: 46, 9: 47,
        10: 86, 11: 48, 12: 16, 13: 17, 14: 18, 15: 19, 16: 21, 17: 20,
        18: 2, 19: 3, 20: 4, 21: 5, 22: 7, 23: 6, 24: 13, 25: 10, 26: 8, 27: 12,
        28: 9, 29: 11, 30: 27, 31: 24, 32: 22, 33: 26, 34: 23, 35: 25, 36: 28,
        37: 38, 38: 36, 39: 40, 40: 37, 41: 39, 42: 43, 43: 51, 44: 53, 45: 49,
        46: 50, 47: 52, 48: 15, 49: 57, 50: 41, 51: 14, 53: 1, 57: 58,
        65: 83, 67: 55, 69: 78, 71: 69, 75: 98, 76: 96, 78: 74, 81: 117,
        82: 82, 83: 79, 84: 80, 85: 81, 86: 75, 87: 76, 88: 77, 89: 71, 91: 72, 92: 73,
        96: 63, 97: 64, 98: 65, 99: 61, 100: 66, 101: 67, 103: 87, 109: 68, 111: 88,
        114: 110, 115: 102, 116: 104, 117: 111, 118: 62, 119: 107, 120: 60, 121: 109,
        122: 59, 123: 105, 124: 106, 125: 108, 126: 103,
    ]
    private static let modifierKeys: [UInt16: UInt32] = [
        54: 126, 55: 125, 56: 42, 58: 56, 59: 29, 60: 54, 61: 100, 62: 97,
    ]

    override var acceptsFirstResponder: Bool { true }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func draw(_ dirtyRect: NSRect) {
        NSColor.windowBackgroundColor.setFill()
        NSBezierPath.fill(dirtyRect)
        if let image, let context = NSGraphicsContext.current?.cgContext {
            context.interpolationQuality = .none
            context.draw(image, in: bounds)
        }
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let tracking { removeTrackingArea(tracking) }
        let tracking = NSTrackingArea(
            rect: .zero, options: [.inVisibleRect, .activeInKeyWindow, .mouseEnteredAndExited, .mouseMoved],
            owner: self, userInfo: nil
        )
        addTrackingArea(tracking)
        self.tracking = tracking
    }

    override func mouseEntered(with event: NSEvent) { position(event) }
    override func mouseMoved(with event: NSEvent) { position(event) }
    override func mouseExited(with event: NSEvent) {
        if buttons.isEmpty { send?(.leave, 0, 0) }
    }
    override func mouseDragged(with event: NSEvent) { position(event) }
    override func rightMouseDragged(with event: NSEvent) { position(event) }
    override func otherMouseDragged(with event: NSEvent) { position(event) }
    override func mouseDown(with event: NSEvent) { button(event, .buttonDown) }
    override func mouseUp(with event: NSEvent) { button(event, .buttonUp) }
    override func rightMouseDown(with event: NSEvent) { button(event, .buttonDown) }
    override func rightMouseUp(with event: NSEvent) { button(event, .buttonUp) }
    override func otherMouseDown(with event: NSEvent) { button(event, .buttonDown) }
    override func otherMouseUp(with event: NSEvent) { button(event, .buttonUp) }

    @discardableResult
    private func position(_ event: NSEvent) -> Bool {
        let point = convert(event.locationInWindow, from: nil)
        guard let image, bounds.contains(point), bounds.width > 0, bounds.height > 0 else { return false }
        let x = min(image.width - 1, Int((point.x - bounds.minX) * CGFloat(image.width) / bounds.width))
        let y = min(image.height - 1, Int((bounds.maxY - point.y) * CGFloat(image.height) / bounds.height))
        send?(.motion, UInt32(x), UInt32(y))
        return true
    }

    private func button(_ event: NSEvent, _ kind: MacMessage) {
        guard (0...4).contains(event.buttonNumber) else { return }
        let code = UInt32(272 + event.buttonNumber)
        let inside = position(event)
        if kind == .buttonDown {
            guard inside, buttons.insert(code).inserted else { return }
        } else {
            guard buttons.remove(code) != nil else { return }
        }
        send?(kind, code, 0)
        if !inside && buttons.isEmpty { send?(.leave, 0, 0) }
    }

    override func scrollWheel(with event: NSEvent) {
        guard position(event) else { return }
        let vertical = Int32(min(1_000_000, max(-1_000_000, -event.scrollingDeltaY * 256)))
        let horizontal = Int32(min(1_000_000, max(-1_000_000, -event.scrollingDeltaX * 256)))
        send?(.scroll, UInt32(bitPattern: vertical), UInt32(bitPattern: horizontal))
    }

    override func keyDown(with event: NSEvent) {
        if !event.isARepeat, let key = Self.keys[event.keyCode] { send?(.key, key, 1) }
    }

    override func keyUp(with event: NSEvent) {
        if let key = Self.keys[event.keyCode] { send?(.key, key, 0) }
    }

    override func flagsChanged(with event: NSEvent) {
        if event.keyCode == 57 {
            send?(.key, 58, 1)
            send?(.key, 58, 0)
        } else {
            syncModifiers()
        }
    }

    func syncModifiers() {
        for (mac, linux) in Self.modifierKeys {
            let down = CGEventSource.keyState(.combinedSessionState, key: mac)
            if down == modifiers.contains(mac) { continue }
            if down {
                modifiers.insert(mac)
            } else {
                modifiers.remove(mac)
            }
            send?(.key, linux, down ? 1 : 0)
        }
    }

    func releaseInput() {
        for button in buttons { send?(.buttonUp, button, 0) }
        buttons.removeAll()
        modifiers.removeAll()
        send?(.leave, 0, 0)
    }
}

if CommandLine.arguments.dropFirst().first.map({ ["-h", "--help"].contains($0) }) == true {
    print(usage)
    exit(0)
}

do {
    let (executable, arguments) = try transport(Array(CommandLine.arguments.dropFirst()))
    signal(SIGPIPE, SIG_IGN)
    let application = NSApplication.shared
    let bridge = Bridge(executable: executable, arguments: arguments)
    application.setActivationPolicy(.regular)
    application.delegate = bridge

    let menu = NSMenu()
    let appItem = NSMenuItem()
    let appMenu = NSMenu()
    appMenu.addItem(withTitle: "Quit MacDisplayBridge", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
    appItem.submenu = appMenu
    menu.addItem(appItem)

    let windowItem = NSMenuItem()
    let windowMenu = NSMenu(title: "Window")
    windowMenu.addItem(withTitle: "Close", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
    windowMenu.addItem(withTitle: "Minimize", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
    windowItem.submenu = windowMenu
    menu.addItem(windowItem)
    application.windowsMenu = windowMenu

    application.mainMenu = menu
    withExtendedLifetime(bridge) { application.run() }
} catch {
    fputs("\(error.localizedDescription)\n", stderr)
    exit(2)
}
