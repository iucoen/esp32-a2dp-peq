import Foundation
import Combine
import AppKit

@MainActor
protocol EQReceiver: AnyObject {
    var connected: Bool { get }
    var status: ReceiverStatus? { get }
    func refresh() async throws
    func command(_ bytes: [UInt8]) async throws
    func loadRAM(_ slot: UInt8) async throws
    func updateRAM(_ profile: WireProfile) async throws
    func readProfile(_ slot: UInt8) async throws -> WireProfile
}

enum ProfileChoice: Hashable {
    case slot(Int), custom, bypass
}

@MainActor
final class Editor: ObservableObject {
    @Published var preset: Preset { didSet { changed() } }
    @Published private(set) var selection = ProfileChoice.custom
    @Published private(set) var slots: [Int: WireProfile] = [:]
    @Published private(set) var busy = false
    @Published private(set) var ready = false
    @Published var notice = "Connect to load the receiver’s settings. Edits apply live."
    @Published var error: String?
    @Published private(set) var opaqueProfile: WireProfile?
    let receiver: any EQReceiver
    private var installing = false
    private var debounce: Task<Void, Never>?
    private var revision = 0
    private var retryUpdate = false
    private var operationTask: Task<Void, Never>?
    private let defaults: UserDefaults

    init(receiver: any EQReceiver, defaults: UserDefaults = .standard) {
        self.receiver = receiver; self.defaults = defaults
        if let data = defaults.data(forKey: "draft"), let p = try? JSONDecoder().decode(Preset.self, from: data), (try? p.wire()) != nil {
            preset = p
        } else { preset = Preset(name: "Custom", preamp: 0) }
    }
    var isBypassed: Bool { selection == .bypass }
    var canEdit: Bool { !isBypassed && opaqueProfile == nil && (!receiver.connected || ready) }
    var canSave: Bool { receiver.connected && ready && canEdit && !busy && validation == nil }
    var validation: String? {
        do { _ = try preset.wire(); return nil } catch { return error.localizedDescription }
    }
    var graphProfile: WireProfile? {
        if isBypassed { return WireProfile(name: "Bypass", preamp: 65535, bands: []) }
        return opaqueProfile ?? (try? preset.wire())
    }
    func slotTitle(_ slot: Int) -> String {
        "\(slot+1) · \(slots[slot]?.name ?? "Empty")"
    }
    private func changed() {
        revision += 1
        if let data = try? JSONEncoder().encode(preset) { defaults.set(data, forKey: "draft") }
        if !installing { schedule() }
    }
    private func install(_ value: Preset) {
        installing = true; preset = value; installing = false
        opaqueProfile = nil
    }
    private func stopPendingUpdate() {
        debounce?.cancel(); retryUpdate = false
    }
    private func schedule() {
        debounce?.cancel()
        guard receiver.connected, ready, canEdit, validation == nil else { return }
        debounce = Task {
            do { try await Task.sleep(nanoseconds: 180_000_000) } catch { return }
            guard !Task.isCancelled, self.receiver.connected, self.ready, self.canEdit else { return }
            if self.busy { self.retryUpdate = true; return }
            self.applyEdits()
        }
    }
    func run(_ operation: @escaping @MainActor () async throws -> Void) {
        guard !busy else { return }
        busy = true; error = nil
        operationTask = Task {
            do { try await operation() }
            catch { self.error = error.localizedDescription }
            self.busy = false
            if self.retryUpdate { self.retryUpdate = false; self.schedule() }
        }
    }
    // Also used by tests to wait for an explicit operation, without sleeping.
    func waitForIdle() async { await operationTask?.value }
    func disconnected() {
        stopPendingUpdate(); ready = false
    }
    func connected() {
        stopPendingUpdate(); ready = false
        run {
            try await self.receiver.refresh()
            guard let status = self.receiver.status else { throw EQError("Receiver status is unavailable.") }
            var saved: [Int: WireProfile] = [:]
            for slot in 0..<8 where status.occupied & (1 << slot) != 0 {
                saved[slot] = try await self.receiver.readProfile(UInt8(slot))
            }
            self.slots = saved
            let profile: WireProfile?
            // An explicitly selected slot is authoritative; do not revive stale RAM.
            if status.selected < 8 {
                guard let savedProfile = saved[Int(status.selected)] else { throw EQError("Selected slot is missing from the receiver status.") }
                try await self.receiver.loadRAM(status.selected)
                profile = savedProfile
                self.selection = .slot(Int(status.selected))
            } else if status.ramLoaded {
                let ram = try await self.receiver.readProfile(254)
                profile = ram
                // Match only name and all seven parameter bytes per editable band.
                // Preamp and coefficients deliberately do not determine slot identity.
                let matches = saved.filter { _, slot in
                    ram.bands.count <= 10 && slot.bands.count == ram.bands.count &&
                    ram.parameters.count == ram.bands.count &&
                    ram.parameters.allSatisfy { $0.count == 7 } &&
                    slot.name == ram.name && slot.parameters == ram.parameters
                }.map(\.key)
                self.selection = status.selected == 255 ? .bypass :
                    (matches.count == 1 ? .slot(matches[0]) : .custom)
            } else {
                profile = nil
                self.selection = status.selected == 255 ? .bypass : .custom
                self.install(Preset(name: "Custom", preamp: 0))
            }
            if let profile {
                do { self.install(try profile.editablePreset()) }
                catch {
                    self.opaqueProfile = profile
                    self.notice = "This profile cannot be parameter-edited. Choose Custom and import an editable preset."
                }
            }
            if !self.isBypassed && status.selected != 254 {
                try await self.receiver.command([5,254])
                try await self.receiver.refresh()
            }
            self.ready = true
            if self.opaqueProfile == nil { self.notice = self.isBypassed ? "Bypassed. Select a profile to edit." : "Edits apply live. Save writes flash." }
        }
    }
    func applyEdits() {
        guard canEdit, ready, receiver.connected, validation == nil else { return }
        let value = preset, start = revision
        run {
            try await self.receiver.updateRAM(value.wire())
            if self.receiver.status?.selected != 254 { try await self.receiver.command([5,254]) }
            try await self.receiver.refresh()
            self.notice = "Edits apply live. Save writes flash."
            if self.revision != start { self.retryUpdate = true }
        }
    }
    func choose(_ choice: ProfileChoice) {
        guard !busy else { return }
        // Selecting a slot is an explicit reload, even when already selected.
        if choice == selection {
            if case .slot = choice {} else { return }
        }
        stopPendingUpdate()
        if !receiver.connected {
            if choice == .custom || choice == .bypass { selection = choice }
            return
        }
        guard ready else { return }
        run {
            switch choice {
            case .bypass:
                try await self.receiver.command([5,255])
                self.selection = .bypass
                self.notice = "Bypassed. Select a profile to edit."
            case .slot(let slot):
                let value: Preset
                if let saved = self.slots[slot] {
                    value = try saved.editablePreset() // Validate before modifying receiver RAM.
                    try await self.receiver.loadRAM(UInt8(slot))
                } else {
                    value = Preset(name: "Slot \(slot+1)", preamp: 0)
                    try await self.receiver.updateRAM(value.wire())
                }
                try await self.receiver.command([5,254])
                self.install(value); self.selection = choice
                self.notice = "Editing slot \(slot+1) live in RAM. Save writes flash."
            case .custom:
                if self.opaqueProfile != nil { self.install(Preset(name: "Custom", preamp: 0)) }
                try await self.receiver.updateRAM(self.preset.wire())
                try await self.receiver.command([5,254])
                self.selection = .custom
                self.notice = "Editing Custom live. Save As chooses its slot and name."
            }
            try await self.receiver.refresh()
        }
    }
    func save() {
        guard case .slot(let slot) = selection else { return }
        saveAs(slot: slot, name: preset.name)
    }
    func saveAs(slot: Int, name: String) {
        guard canSave, (0..<8).contains(slot) else { return }
        var value = preset; value.name = name
        do { _ = try value.wire() } catch { self.error = error.localizedDescription; return }
        stopPendingUpdate()
        let start = revision
        run {
            let expected = try value.wire()
            try await self.receiver.updateRAM(expected)
            try await self.receiver.command([4,UInt8(slot)])
            let saved = try await self.receiver.readProfile(UInt8(slot))
            guard saved == expected else { throw EQError("Saved coefficients or parameters did not match readback.") }
            self.slots[slot] = saved
            if self.revision == start { self.install(value) }
            else {
                // Keep edits made while flash save/readback was in flight.
                var latest = self.preset; latest.name = name
                self.install(latest); self.retryUpdate = true
            }
            self.selection = .slot(slot)
            try await self.receiver.refresh()
            self.notice = "Saved and verified slot \(slot+1). Edits continue live."
        }
    }
    func useImportedPreset(_ value: Preset) {
        guard !busy, !isBypassed else { return }
        do { _ = try value.wire() } catch { self.error = error.localizedDescription; return }
        stopPendingUpdate(); install(value); selection = .custom
        notice = "Imported \(value.name). Edits apply live; Save As chooses a slot."
        if receiver.connected { applyEdits() }
    }
    func importPreset() {
        let panel = NSOpenPanel(); panel.allowedContentTypes = [.json, .plainText]; panel.canChooseDirectories = false
        guard panel.runModal() == .OK, let url = panel.url else { return }
        do {
            let data = try Data(contentsOf: url)
            let value = try url.pathExtension.lowercased() == "json"
                ? JSONDecoder().decode(Preset.self, from: data)
                : Preset.parse(String(decoding: data, as: UTF8.self), name: url.deletingPathExtension().lastPathComponent)
            useImportedPreset(value)
        } catch { self.error = error.localizedDescription }
    }
    func exportPreset(text: Bool) {
        guard canEdit, validation == nil else { return }
        let panel = NSSavePanel(); panel.allowedContentTypes = text ? [.plainText] : [.json]
        panel.nameFieldStringValue = preset.name + (text ? ".txt" : ".json")
        guard panel.runModal() == .OK, let url = panel.url else { return }
        do {
            let encoder = JSONEncoder(); encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
            let data = try text ? Data(preset.text.utf8) : encoder.encode(preset)
            try data.write(to: url, options: .atomic)
            notice = "Exported \(url.lastPathComponent)."
        } catch { self.error = error.localizedDescription }
    }
}
