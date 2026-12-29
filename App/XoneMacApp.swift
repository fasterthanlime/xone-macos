// SPDX-License-Identifier: GPL-2.0-or-later
import AppKit
import GameController
import SwiftUI
import SystemExtensions

@main
struct XoneMacApp: App {
    @StateObject private var driver = Driver()
    @StateObject private var monitor = ControllerMonitor()

    var body: some Scene {
        Window("XoneMac", id: "main") {
            ControlView(driver: driver, monitor: monitor, inMenuBar: false)
                .frame(width: 340)
        }
        .windowResizability(.contentSize)

        MenuBarExtra {
            ControlView(driver: driver, monitor: monitor, inMenuBar: true)
                .frame(width: 300)
        } label: {
            MenuBarLabel(count: monitor.controllers.count)
        }
        .menuBarExtraStyle(.window)
    }
}

private struct MenuBarLabel: View {
    let count: Int

    var body: some View {
        HStack(spacing: 4) {
            Image(systemName: count > 0 ? "gamecontroller.fill" : "gamecontroller")
            if count > 0 {
                Text("\(count)")
                    .monospacedDigit()
            }
        }
        .accessibilityLabel(count > 0 ? "XoneMac, \(count) connected" : "XoneMac")
    }
}

private struct ControlView: View {
    @ObservedObject var driver: Driver
    @ObservedObject var monitor: ControllerMonitor
    let inMenuBar: Bool

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack(spacing: 8) {
                Circle()
                    .fill(driver.statusColor)
                    .frame(width: 8, height: 8)
                Text(driver.statusTitle)
                    .font(.headline)
                Spacer()
                if driver.isBusy {
                    ProgressView()
                        .controlSize(.small)
                }
            }

            Text(driver.message)
                .font(.callout)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
                .textSelection(.enabled)

            Divider()

            VStack(alignment: .leading, spacing: 6) {
                Text("Controllers")
                    .font(.subheadline)
                    .foregroundStyle(.secondary)

                if monitor.controllers.isEmpty {
                    Text("No controllers connected")
                        .font(.callout)
                        .foregroundStyle(.tertiary)
                } else {
                    ForEach(monitor.controllers) { item in
                        HStack(spacing: 8) {
                            Image(systemName: "gamecontroller.fill")
                                .foregroundStyle(.tint)
                            Text(item.displayName)
                                .lineLimit(1)
                            Spacer()
                        }
                    }
                }
            }

            Divider()

            HStack(spacing: 8) {
                Button("Turn On") { driver.turnOn() }
                    .disabled(driver.isBusy)
                Button("Turn Off") { driver.turnOff() }
                    .disabled(driver.isBusy)
                Spacer()
                Button {
                    driver.refreshStatus()
                    monitor.refresh()
                } label: {
                    Image(systemName: "arrow.clockwise")
                }
                .help("Refresh driver and controller status")
                .disabled(driver.isBusy)
            }

            if driver.needsApproval {
                Button("Open Driver Extensions Settings…") {
                    openDriverExtensionsSettings()
                }
                .frame(maxWidth: .infinity)
            }

            if inMenuBar {
                Divider()
                HStack {
                    Button("Driver Settings…") {
                        openDriverExtensionsSettings()
                    }
                    .buttonStyle(.borderless)
                    .foregroundStyle(.secondary)
                    Spacer()
                    Button("Quit XoneMac") {
                        NSApplication.shared.terminate(nil)
                    }
                    .buttonStyle(.borderless)
                }
                .font(.callout)
            }
        }
        .padding(16)
        .onAppear {
            driver.refreshStatus()
            monitor.refresh()
        }
    }

    private func openDriverExtensionsSettings() {
        let urls = [
            "x-apple.systempreferences:com.apple.LoginItems-Settings.extension",
            "x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension",
        ]
        for raw in urls {
            if let url = URL(string: raw), NSWorkspace.shared.open(url) {
                return
            }
        }
    }
}

struct ControllerItem: Identifiable, Equatable {
    let id: ObjectIdentifier
    let name: String
    let slotNumber: Int?

    var displayName: String {
        if let slotNumber {
            return "\(name) (Player \(slotNumber))"
        }
        return name
    }
}

@MainActor
final class ControllerMonitor: ObservableObject {
    @Published private(set) var controllers: [ControllerItem] = []
    private var observers: [NSObjectProtocol] = []

    init() {
        let center = NotificationCenter.default
        let names: [Notification.Name] = [
            .GCControllerDidConnect,
            .GCControllerDidDisconnect,
            NSApplication.didBecomeActiveNotification,
        ]
        for name in names {
            let token = center.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor [weak self] in
                    self?.refresh()
                }
            }
            observers.append(token)
        }
        refresh()
    }

    deinit {
        let center = NotificationCenter.default
        for token in observers {
            center.removeObserver(token)
        }
    }

    func refresh() {
        controllers = GCController.controllers().map { controller in
            let index = controller.playerIndex
            let slot: Int? = index == .indexUnset ? nil : index.rawValue + 1
            return ControllerItem(
                id: ObjectIdentifier(controller),
                name: controller.vendorName ?? "Controller",
                slotNumber: slot
            )
        }
    }
}

@MainActor
final class Driver: NSObject, ObservableObject, OSSystemExtensionRequestDelegate {
    enum State {
        case unknown
        case off
        case on
        case awaitingApproval
        case rebootRequired
        case error
    }

    private enum RequestKind {
        case activate
        case deactivate
        case query
    }

    @Published private(set) var state: State = .unknown
    @Published private(set) var isBusy = false
    @Published private(set) var message = "Checking driver status…"

    var needsApproval: Bool { state == .awaitingApproval }

    var statusTitle: String {
        switch state {
        case .unknown: return "XoneMac"
        case .off: return "Driver Off"
        case .on: return "Driver Active"
        case .awaitingApproval: return "Approval Needed"
        case .rebootRequired: return "Restart Required"
        case .error: return "Driver Error"
        }
    }

    var statusColor: Color {
        switch state {
        case .on: return .green
        case .awaitingApproval, .rebootRequired: return .orange
        case .error: return .red
        case .off, .unknown: return .secondary
        }
    }

    private let identifier: String?
    private var activeRequest: (id: ObjectIdentifier, kind: RequestKind)?

    override init() {
        if let bundleID = Bundle.main.bundleIdentifier {
            self.identifier = bundleID + ".driver"
        } else {
            self.identifier = nil
        }
        super.init()
        refreshStatus()
    }

    func refreshStatus() {
        guard !isBusy else { return }
        guard let identifier else {
            state = .error
            message = "Missing app bundle identifier."
            return
        }
        submit(.propertiesRequest(forExtensionWithIdentifier: identifier, queue: .main), kind: .query)
    }

    func turnOn() {
        guard !isBusy else { return }
        guard let identifier else {
            state = .error
            message = "Missing app bundle identifier."
            return
        }
        submit(.activationRequest(forExtensionWithIdentifier: identifier, queue: .main), kind: .activate)
    }

    func turnOff() {
        guard !isBusy else { return }
        guard let identifier else {
            state = .error
            message = "Missing app bundle identifier."
            return
        }
        submit(.deactivationRequest(forExtensionWithIdentifier: identifier, queue: .main), kind: .deactivate)
    }

    private func submit(_ request: OSSystemExtensionRequest, kind: RequestKind) {
        activeRequest = (ObjectIdentifier(request), kind)
        if kind != .query {
            isBusy = true
            message = kind == .activate ? "Turning driver on…" : "Turning driver off…"
        }
        request.delegate = self
        OSSystemExtensionManager.shared.submitRequest(request)
    }

    nonisolated func request(_ request: OSSystemExtensionRequest,
                             actionForReplacingExtension existing: OSSystemExtensionProperties,
                             withExtension new: OSSystemExtensionProperties)
        -> OSSystemExtensionRequest.ReplacementAction {
        .replace
    }

    nonisolated func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        let reqID = ObjectIdentifier(request)
        Task { @MainActor [weak self] in
            guard let self, self.activeRequest?.id == reqID else { return }
            self.isBusy = false
            self.state = .awaitingApproval
            self.message =
                "Keep XoneMac open and allow it in System Settings > General > Login Items & Extensions > Driver Extensions."
        }
    }

    nonisolated func request(_ request: OSSystemExtensionRequest,
                             foundProperties properties: [OSSystemExtensionProperties]) {
        let reqID = ObjectIdentifier(request)
        let isEnabled = properties.contains { $0.isEnabled && !$0.isUninstalling }
        let isAwaiting = properties.contains { $0.isAwaitingUserApproval }
        let isUninstalling = properties.contains { $0.isUninstalling }
        Task { @MainActor [weak self] in
            guard let self, self.activeRequest?.id == reqID else { return }
            self.activeRequest = nil
            self.isBusy = false
            if isEnabled {
                self.state = .on
                self.message = "Driver is active for Xbox Wireless Adapter (045e:02e6 / 045e:02fe)."
            } else if isAwaiting {
                self.state = .awaitingApproval
                self.message =
                    "Allow XoneMac in System Settings > General > Login Items & Extensions > Driver Extensions."
            } else if isUninstalling {
                self.state = .rebootRequired
                self.message = "Driver removal is pending a restart."
            } else {
                self.state = .off
                self.message = "Click Turn On to install the Xbox Wireless Adapter driver."
            }
        }
    }

    nonisolated func request(_ request: OSSystemExtensionRequest,
                             didFinishWithResult result: OSSystemExtensionRequest.Result) {
        let reqID = ObjectIdentifier(request)
        Task { @MainActor [weak self] in
            guard let self, let active = self.activeRequest, active.id == reqID else { return }
            self.activeRequest = nil
            self.isBusy = false
            guard active.kind != .query else { return }

            if result == .willCompleteAfterReboot {
                self.state = .rebootRequired
                self.message = active.kind == .activate
                    ? "Restart your Mac to finish turning the driver on."
                    : "Restart your Mac to finish turning the driver off."
            } else if active.kind == .activate {
                self.state = .on
                self.message = "The driver is on. Unplug and replug the Xbox Wireless Adapter."
            } else {
                self.state = .off
                self.message = "The driver is off."
            }
        }
    }

    nonisolated func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        let reqID = ObjectIdentifier(request)
        let nsError = error as NSError
        Task { @MainActor [weak self] in
            guard let self, let active = self.activeRequest, active.id == reqID else { return }
            self.activeRequest = nil
            self.isBusy = false
            if active.kind == .query {
                self.state = .off
                self.message = "Click Turn On to install the Xbox Wireless Adapter driver."
                return
            }
            self.state = .error
            self.message = Self.describe(error: nsError, kind: active.kind)
        }
    }

    private static func describe(error: NSError, kind: RequestKind) -> String {
        if error.domain == OSSystemExtensionErrorDomain,
           let code = OSSystemExtensionError.Code(rawValue: error.code) {
            switch code {
            case .unsupportedParentBundleLocation:
                return "Move XoneMac.app to /Applications before turning the driver on or off."
            case .extensionNotFound:
                return kind == .deactivate
                    ? "The driver is not currently installed."
                    : "Driver extension bundle not found inside XoneMac.app."
            case .requestCanceled:
                return "The driver request was canceled."
            case .requestSuperseded:
                return "The driver request was replaced by a newer request."
            case .authorizationRequired:
                return "Administrator authorization is required to change the driver."
            case .forbiddenBySystemPolicy:
                return "Blocked by macOS system policy. Check System Settings > Privacy & Security."
            case .codeSignatureInvalid, .validationFailed, .missingEntitlement:
                return "Driver signing or entitlements failed validation (\(code.rawValue))."
            default:
                break
            }
        }
        return "That didn't work: \(error.localizedDescription)"
    }
}
