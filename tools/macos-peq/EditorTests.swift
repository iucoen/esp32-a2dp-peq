import Foundation

@MainActor
final class MockReceiver: EQReceiver {
    var connected = true
    var status: ReceiverStatus?
    var ram: WireProfile?
    var saved: [Int: WireProfile]
    var commands: [[UInt8]] = []
    var updates: [WireProfile] = []
    var commits: [Int] = []
    var failure = false
    var beforeCommit: (() -> Void)?
    init(selected: UInt8 = 254, ram: WireProfile? = nil, saved: [Int: WireProfile] = [:]) {
        self.ram = ram; self.saved = saved
        status = ReceiverStatus(version: 4, selected: selected, occupied: 0, filters: true, eligible: true,
                                ramLoaded: ram != nil, rate: 44100, desired: 1, applied: 1)
    }
    func refresh() async throws {
        status?.occupied = saved.keys.reduce(UInt8(0)) { $0 | UInt8(1 << $1) }
        status?.ramLoaded = ram != nil
    }
    func command(_ bytes: [UInt8]) async throws {
        commands.append(bytes)
        switch bytes[0] {
        case 5: status?.selected = bytes[1]
        case 4:
            beforeCommit?()
            if failure { throw EQError("Simulated save failure") }
            guard let ram else { throw EQError("No RAM") }
            saved[Int(bytes[1])] = ram; commits.append(Int(bytes[1]))
        default: break
        }
    }
    func loadRAM(_ slot: UInt8) async throws {
        commands.append([1,slot])
        guard let value = saved[Int(slot)] else { throw EQError("Empty slot") }
        ram = value; status?.ramLoaded = true
    }
    func updateRAM(_ profile: WireProfile) async throws { updates.append(profile); ram = profile; status?.ramLoaded = true }
    func readProfile(_ slot: UInt8) async throws -> WireProfile {
        guard let value = slot == 254 ? ram : saved[Int(slot)] else { throw EQError("Missing profile") }
        return value
    }
}

@main
struct EditorTests {
    @MainActor static func main() async throws {
        let defaults = UserDefaults(suiteName: "peq-editor-tests-\(UUID().uuidString)")!
        let live = try Preset(name: "Receiver", preamp: -4, bands: [Band(frequency: 1000, gain: 3, q: 1)]).wire()
        let saved = try Preset(name: "Saved", preamp: -6, bands: [Band(frequency: 2000, gain: -2, q: 1)]).wire()
        let oldDraft = Preset(name: "Old draft", preamp: -20)
        defaults.set(try JSONEncoder().encode(oldDraft), forKey: "draft")
        let receiver = MockReceiver(ram: live, saved: [2:saved])
        let editor = Editor(receiver: receiver, defaults: defaults)
        editor.connected(); await editor.waitForIdle()
        precondition(editor.ready && editor.canEdit && editor.selection == .custom)
        precondition(editor.preset.name == "Receiver" && receiver.updates.isEmpty && receiver.commands.isEmpty)
        // Edits are live by default, coalescing multiple changes into one update.
        editor.preset.bands[0].gain = 2
        editor.preset.bands[0].gain = 1
        try await Task.sleep(nanoseconds: 300_000_000)
        await editor.waitForIdle()
        let edited = try editor.preset.wire()
        precondition(receiver.updates.count == 1 && receiver.ram?.bands == edited.bands)
        editor.choose(.slot(2)); await editor.waitForIdle()
        precondition(editor.selection == .slot(2) && editor.preset.name == "Saved" && receiver.status?.selected == 254)
        editor.preset.preamp = -7
        editor.save(); await editor.waitForIdle()
        precondition(receiver.commits == [2] && editor.selection == .slot(2))
        let savedEdit = try editor.preset.wire()
        precondition(receiver.saved[2]?.preamp == savedEdit.preamp)
        // Reselecting the current slot cancels queued edits and restores last save.
        let beforeReload = receiver.saved[2]
        editor.preset.preamp = -12
        editor.preset.bands[0].gain = -5
        editor.choose(.slot(2)); await editor.waitForIdle()
        let reloaded = try editor.preset.wire()
        precondition(reloaded == beforeReload && receiver.ram == beforeReload)
        try await Task.sleep(nanoseconds: 300_000_000)
        precondition(receiver.ram == beforeReload && receiver.commits == [2])
        let imported = Preset(name: "Imported", preamp: -3, bands: [Band(enabled: false)])
        editor.useImportedPreset(imported); await editor.waitForIdle()
        precondition(editor.selection == .custom && receiver.commits == [2] && receiver.ram?.name == "Imported")
        editor.saveAs(slot: 5, name: "New name"); await editor.waitForIdle()
        precondition(editor.selection == .slot(5) && editor.preset.name == "New name" && receiver.saved[5]?.name == "New name")
        // A later edit must survive an in-flight save and its readback.
        receiver.beforeCommit = { editor.preset.preamp = -9 }
        editor.save(); await editor.waitForIdle()
        receiver.beforeCommit = nil
        precondition(editor.preset.preamp == -9)
        try await Task.sleep(nanoseconds: 300_000_000)
        await editor.waitForIdle()
        // Bypass cancels queued edits and disables editing and saving.
        editor.preset.preamp = -8
        let count = receiver.updates.count
        editor.choose(.bypass); await editor.waitForIdle()
        try await Task.sleep(nanoseconds: 300_000_000)
        precondition(!editor.canEdit && !editor.canSave && receiver.status?.selected == 255 && receiver.updates.count == count)
        editor.choose(.custom); await editor.waitForIdle()
        precondition(editor.canEdit && editor.selection == .custom && receiver.status?.selected == 254)
        // Empty slots start flat, and save to that same destination.
        editor.choose(.slot(0)); await editor.waitForIdle()
        precondition(editor.selection == .slot(0) && editor.preset.preamp == 0 && editor.preset.bands.count == 10)
        editor.save(); await editor.waitForIdle()
        precondition(receiver.commits.last == 0)
        // A failed save leaves Custom and its save destination unchanged.
        editor.choose(.custom); await editor.waitForIdle()
        receiver.failure = true
        editor.saveAs(slot: 7, name: "Failure"); await editor.waitForIdle()
        precondition(editor.selection == .custom && editor.error != nil && receiver.saved[7] == nil)
        // A selected saved slot is authoritative even if old RAM exists.
        let bootReceiver = MockReceiver(selected: 2, ram: live, saved: [2:saved])
        let bootEditor = Editor(receiver: bootReceiver, defaults: defaults)
        bootEditor.connected(); await bootEditor.waitForIdle()
        precondition(bootEditor.selection == .slot(2) && bootEditor.preset.name == "Saved" && bootReceiver.updates.isEmpty)
        // Starting in bypass preserves bypass without uploading a local draft.
        let bypassReceiver = MockReceiver(selected: 255, ram: live)
        let bypassEditor = Editor(receiver: bypassReceiver, defaults: defaults)
        bypassEditor.connected(); await bypassEditor.waitForIdle()
        precondition(bypassEditor.isBypassed && !bypassEditor.canEdit && bypassReceiver.commands.isEmpty && bypassReceiver.updates.isEmpty)
        // Match existing RAM locally using only name and all seven parameter bytes.
        var differentDSP = saved
        differentDSP.preamp = 10000
        differentDSP.bands[0][0] += 1
        var differentName = saved; differentName.name = "Other"
        var differentQ = saved; differentQ.parameters[0][2] ^= 1
        var differentEnabled = saved; differentEnabled.parameters[0][6] ^= 128
        var fewerBands = saved; fewerBands.bands = []; fewerBands.parameters = []
        let ten = try Preset().wire()
        var lastBandChanged = ten; lastBandChanged.parameters[9][4] ^= 1
        let matches: [(WireProfile, [Int:WireProfile], ProfileChoice)] = [
            (saved, [2:saved], .slot(2)),
            (differentDSP, [2:saved], .slot(2)), // Ignore preamp and coefficients.
            (differentName, [2:saved], .custom),
            (differentQ, [2:saved], .custom),
            (differentEnabled, [2:saved], .custom),
            (fewerBands, [2:saved], .custom),
            (saved, [2:saved, 4:saved], .custom), // Ambiguous destination.
            (ten, [7:ten], .slot(7)),
            (lastBandChanged, [7:ten], .custom), // Compare disabled bands, including band ten.
        ]
        for (ram, slots, expected) in matches {
            let matchingReceiver = MockReceiver(ram: ram, saved: slots)
            let matchingEditor = Editor(receiver: matchingReceiver, defaults: defaults)
            matchingEditor.connected(); await matchingEditor.waitForIdle()
            precondition(matchingEditor.selection == expected)
            precondition(matchingReceiver.updates.isEmpty && matchingReceiver.commands.isEmpty)
        }
        // Reject >10 bands without truncation or modifying device RAM.
        let large = WireProfile(name: "Large", preamp: 65535, bands: Array(repeating: [1<<30,0,0,0,0], count: 11))
        let largeReceiver = MockReceiver(ram: large)
        let largeEditor = Editor(receiver: largeReceiver, defaults: defaults)
        largeEditor.connected(); await largeEditor.waitForIdle()
        precondition(largeEditor.opaqueProfile != nil && !largeEditor.canEdit && largeReceiver.updates.isEmpty)
        // Import can explicitly replace an uneditable RAM profile.
        largeEditor.useImportedPreset(imported); await largeEditor.waitForIdle()
        precondition(largeEditor.canEdit && largeReceiver.ram?.name == "Imported")
        let emptyReceiver = MockReceiver(selected: 255)
        let emptyEditor = Editor(receiver: emptyReceiver, defaults: defaults)
        emptyEditor.connected(); await emptyEditor.waitForIdle()
        precondition(emptyEditor.isBypassed && emptyReceiver.updates.isEmpty)
        emptyEditor.choose(.custom); await emptyEditor.waitForIdle()
        precondition(emptyEditor.canEdit && emptyReceiver.ram?.bands.count == 10 && emptyReceiver.status?.selected == 254)
        print("Connection hydration, default live editing, slot/custom/save-as, bypass, and failed-save tests passed")
    }
}
