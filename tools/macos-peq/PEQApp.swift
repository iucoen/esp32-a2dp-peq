import SwiftUI
import AppKit
import UniformTypeIdentifiers

struct ResponseGraph: View {
    let profile: WireProfile?
    var filters = true
    var body: some View {
        Canvas { context, size in
            let plot = CGRect(x: 46, y: 28, width: max(1,size.width-67), height: max(1,size.height-65))
            func x(_ hz: Double) -> Double { plot.minX+plot.width*log10(hz/20)/3 }
            func y(_ db: Double) -> Double { plot.midY-db*plot.height/24 }
            func label(_ text: String, _ point: CGPoint, anchor: UnitPoint = .center) {
                context.draw(Text(text).font(.system(size: 10)).foregroundColor(.secondary), at: point, anchor: anchor)
            }
            for db in stride(from: -12, through: 12, by: 3) {
                var path = Path(); path.move(to: CGPoint(x: plot.minX,y: y(Double(db)))); path.addLine(to: CGPoint(x: plot.maxX,y: y(Double(db))))
                context.stroke(path, with: .color(.secondary.opacity(db == 0 ? 0.5 : 0.18)), lineWidth: db == 0 ? 1 : 0.5)
                label("\(db)", CGPoint(x: plot.minX-8,y: y(Double(db))), anchor: .trailing)
            }
            for hz in [20.0,50,100,200,500,1000,2000,5000,10000,20000] {
                var path = Path(); path.move(to: CGPoint(x: x(hz),y: plot.minY)); path.addLine(to: CGPoint(x: x(hz),y: plot.maxY))
                context.stroke(path, with: .color(.secondary.opacity(0.18)), lineWidth: 0.5)
                label(hz >= 1000 ? "\(Int(hz/1000))k" : "\(Int(hz))", CGPoint(x: x(hz),y: plot.maxY+13))
            }
            label("Parametric EQ response · dB", CGPoint(x: plot.minX,y: 10), anchor: .leading)
            label("Frequency (Hz) · 44.1 kHz design", CGPoint(x: plot.midX,y: size.height-5))
            guard let profile else {
                label("Correct invalid parameters to show the response", CGPoint(x: plot.midX,y: plot.midY)); return
            }
            // Add exact band centers to the logarithmic samples for narrow peaks.
            var frequencies = (0...960).map { 20*pow(1000,Double($0)/960) }
            for p in profile.parameters where p.count == 7 {
                let fc = Double(Int(p[0]) | Int(p[1])<<8)
                if fc >= 20 && fc <= 20000 { frequencies.append(fc) }
            }
            frequencies.sort()
            let samples = frequencies.map { (x($0), profile.response(at: $0, filters: filters)) }
            let peak = samples.map { $0.1 }.max() ?? 0
            let clipping = peak + profile.preampDB > 0.001
            var clipped = context; clipped.clip(to: Path(plot))
            var response = Path()
            for (i,sample) in samples.enumerated() {
                let p = CGPoint(x: sample.0, y: y(sample.1))
                if i == 0 { response.move(to: p) } else { response.addLine(to: p) }
            }
            clipped.stroke(response, with: .color(.accentColor), lineWidth: 2)
            var ceiling = Path(); let ceilingY = max(plot.minY+1,min(plot.maxY-1,y(-profile.preampDB)))
            ceiling.move(to: CGPoint(x: plot.minX,y: ceilingY)); ceiling.addLine(to: CGPoint(x: plot.maxX,y: ceilingY))
            clipped.stroke(ceiling, with: .color(clipping ? .red : .secondary), style: StrokeStyle(lineWidth: 1, dash: [2,4]))
            label(clipping ? "Headroom exceeded — reduce preamp" : "Dotted line: headroom ceiling", CGPoint(x: plot.maxX,y: 10), anchor: .trailing)
        }
        .accessibilityLabel("Frequency response graph, 20 hertz to 20 kilohertz, minus 12 to plus 12 decibels. Dotted line shows preamp headroom.")
    }
}

private struct NumberField: NSViewRepresentable {
    let title: String
    @Binding var value: Double
    let digits: Int
    @Environment(\.locale) private var locale
    @Environment(\.isEnabled) private var isEnabled

    init(title: String, value: Binding<Double>, digits: Int) {
        self.title = title
        _value = value
        self.digits = digits
    }

    private var display: String {
        value.formatted(.number.locale(locale).grouping(.never).precision(.fractionLength(digits)))
    }

    func makeNSView(context: Context) -> NSTextField {
        let field = NSTextField(string: "")
        field.placeholderString = title
        field.isEditable = true
        field.bezelStyle = .roundedBezel
        field.delegate = context.coordinator
        return field
    }

    func updateNSView(_ field: NSTextField, context: Context) {
        context.coordinator.field = self
        field.isEnabled = isEnabled
        guard field.currentEditor() == nil else { return }
        context.coordinator.refresh(field)
    }

    func makeCoordinator() -> Coordinator { Coordinator(field: self) }

    @MainActor
    final class Coordinator: NSObject, NSTextFieldDelegate {
        var field: NumberField
        private var displayed = ""
        private var displayedValue: Double?

        init(field: NumberField) { self.field = field }

        func refresh(_ control: NSTextField) {
            displayed = field.display
            displayedValue = field.value
            if control.stringValue != displayed { control.stringValue = displayed }
        }

        func controlTextDidEndEditing(_ notification: Notification) {
            guard let control = notification.object as? NSTextField else { return }
            // Keep the draft as text until AppKit ends the edit. An untouched
            // rounded display must never replace the underlying precise value.
            let text = control.stringValue
            if text != displayed, field.value == displayedValue {
                let normalized = text.trimmingCharacters(in: .whitespacesAndNewlines)
                    .replacingOccurrences(of: field.locale.decimalSeparator ?? ".", with: ".")
                    .replacingOccurrences(of: "−", with: "-")
                if let value = Double(normalized), value.isFinite, value != field.value {
                    field.value = value
                }
            }
            refresh(control)
        }
    }
}

struct BandRow: View {
    let index: Int
    @Binding var band: Band
    var body: some View {
        HStack(spacing: 12) {
            Toggle("\(index+1)", isOn: $band.enabled).frame(width: 45).toggleStyle(.checkbox)
            Picker("Filter", selection: $band.kind) {
                ForEach(FilterKind.allCases, id: \.self) { kind in Text(kind.title).tag(kind) }
            }.labelsHidden().frame(width: 112).accessibilityLabel("Band \(index+1) filter type")
            NumberField(title: "Hz", value: $band.frequency, digits: 0)
                .frame(width: 78).accessibilityLabel("Band \(index+1) frequency in hertz")
            Slider(value: $band.gain, in: min(-24,band.gain)...max(24,band.gain), step: 0.25)
                .disabled(!band.kind.hasGain).accessibilityLabel("Band \(index+1) gain")
            NumberField(title: "dB", value: $band.gain, digits: 1)
                .frame(width: 68).disabled(!band.kind.hasGain).accessibilityLabel("Band \(index+1) gain in decibels")
            NumberField(title: "Q", value: $band.q, digits: 2)
                .frame(width: 68).disabled(!band.kind.hasGain).accessibilityLabel("Band \(index+1) Q")
        }
    }
}

struct ContentView: View {
    @ObservedObject var editor: Editor
    @ObservedObject var bluetooth: BluetoothEQ
    @State private var deviceID: UUID?
    @State private var showSaveAs = false
    @State private var saveSlot = 0
    @State private var saveName = ""
    private var saveNameValid: Bool {
        !saveName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty && saveName.utf8.count <= 15 && !saveName.contains("\0")
    }
    private var profileTitle: String {
        switch editor.selection {
        case .slot(let slot): return editor.slotTitle(slot)
        case .custom: return "Custom"
        case .bypass: return "Bypass"
        }
    }
    private func finishNumberEdit() {
        _ = NSApp.keyWindow?.makeFirstResponder(nil)
    }
    private func chooseProfile(_ choice: ProfileChoice) {
        finishNumberEdit()
        editor.choose(choice)
    }
    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack(spacing: 10) {
                if bluetooth.connected {
                    Label(bluetooth.receiverName, systemImage: "checkmark.circle.fill")
                        .foregroundStyle(.green)
                        .lineLimit(1).truncationMode(.middle)
                        .help("Connected to \(bluetooth.receiverName)")
                    if let status = bluetooth.status {
                        Text("\(status.selection) · \(status.rate == 0 ? "No playback yet" : "\(status.rate) Hz") · \(status.desired == status.applied ? "Applied" : "Pending")")
                            .font(.caption).foregroundStyle(.secondary)
                            .lineLimit(1).layoutPriority(1)
                            .help(status.desired == status.applied ? "Latest settings applied" : "Settings will apply at the next audio block")
                        if status.rate != 0 && status.rate != 44100 {
                            Image(systemName: "exclamationmark.triangle.fill")
                                .foregroundStyle(.orange)
                                .help("Filters apply only during 44.1 kHz playback; other sample rates retain the profile preamp.")
                                .accessibilityLabel("Filters bypassed at this sample rate; preamp retained")
                        }
                        Spacer(minLength: 0)
                    } else {
                        Text("Reading status…").font(.caption).foregroundStyle(.secondary)
                        Spacer(minLength: 0)
                    }
                    Button("Disconnect") { bluetooth.disconnect() }.disabled(editor.busy)
                } else {
                    Picker("Receiver", selection: $deviceID) {
                        Text("Choose a receiver").tag(Optional<UUID>.none)
                        ForEach(bluetooth.devices, id: \.identifier) { device in
                            Text(device.name ?? device.identifier.uuidString).tag(Optional(device.identifier))
                        }
                    }.labelsHidden().frame(width: 200).disabled(bluetooth.connecting)
                    Text(bluetooth.message).font(.caption).foregroundStyle(.secondary)
                        .lineLimit(1).help(bluetooth.message)
                    Spacer(minLength: 0)
                    Button(bluetooth.connecting ? "Connecting…" : "Connect") {
                        if let device = bluetooth.devices.first(where: { $0.identifier == deviceID }) { bluetooth.connect(device) }
                    }.disabled(deviceID == nil || bluetooth.connecting)
                }
            }
            Divider()
            HStack(spacing: 10) {
                Text("Profile").frame(width: 60, alignment: .leading)
                Menu {
                    Button("Bypass") { chooseProfile(.bypass) }
                    Divider()
                    ForEach(0..<8) { slot in
                        Button(editor.slotTitle(slot)) { chooseProfile(.slot(slot)) }
                            .disabled(!bluetooth.connected)
                    }
                    Divider()
                    Button("Custom") { chooseProfile(.custom) }
                } label: {
                    Text(profileTitle).frame(maxWidth: .infinity, alignment: .leading)
                }
                .menuStyle(.borderedButton).frame(width: 200)
                .accessibilityLabel("Profile")
                .disabled(editor.busy || (bluetooth.connected && !editor.ready))
                Spacer(minLength: 0)
                Button("Import…") {
                    finishNumberEdit()
                    editor.importPreset()
                }.keyboardShortcut("o")
                    .disabled(editor.isBypassed || editor.busy || (bluetooth.connected && !editor.ready))
                Menu("Export") {
                    Button("Editable preset (.json)…") {
                        finishNumberEdit()
                        editor.exportPreset(text: false)
                    }
                    Button("Equalizer APO text…") {
                        finishNumberEdit()
                        editor.exportPreset(text: true)
                    }
                }.fixedSize().disabled(!editor.canEdit || editor.validation != nil)
                Button(editor.selection == .custom ? "Save As…" : "Save") {
                    finishNumberEdit()
                    if editor.selection == .custom {
                        saveSlot = (0..<8).first(where: { editor.slots[$0] == nil }) ?? 0
                        saveName = editor.preset.name
                        showSaveAs = true
                    } else { editor.save() }
                }.disabled(!editor.canSave)
                ProgressView().controlSize(.small).opacity(editor.busy ? 1 : 0)
            }
            HStack(spacing: 10) {
                Text("Preamp").frame(width: 60, alignment: .leading)
                Slider(value: $editor.preset.preamp, in: min(-24,editor.preset.preamp)...0, step: 0.25)
                    .frame(width: 200)
                    .accessibilityLabel("Preamp gain")
                NumberField(title: "dB", value: $editor.preset.preamp, digits: 1)
                    .frame(width: 68).accessibilityLabel("Preamp in decibels")
                Text("dB").foregroundStyle(.secondary)
                Spacer(minLength: 0)
                Toggle("EQ", isOn: Binding(
                    get: { bluetooth.status?.filters ?? true },
                    set: { enabled in
                        editor.run {
                            try await bluetooth.command([6, enabled ? 1 : 0])
                            try await bluetooth.refresh()
                        }
                    }
                ))
                .toggleStyle(.switch).controlSize(.small).fixedSize()
                .disabled(!bluetooth.connected || editor.busy)
                .accessibilityLabel("Enable EQ filters")
                .help("Enable or bypass EQ filters while retaining the profile preamp")
            }.disabled(!editor.canEdit)
            ResponseGraph(profile: editor.graphProfile, filters: !editor.isBypassed && (bluetooth.status?.filters ?? true))
                .frame(height: 200).background(.background.opacity(0.5), in: RoundedRectangle(cornerRadius: 8))
            HStack {
                Text("PARAMETRIC FILTERS").font(.caption.bold()).foregroundStyle(.secondary)
                Spacer()
                Stepper("\(editor.preset.bands.count) / 10 bands", value: Binding(get: { editor.preset.bands.count }, set: { count in
                    if count > editor.preset.bands.count { editor.preset.bands.append(Band(enabled: false)) }
                    else { editor.preset.bands = Array(editor.preset.bands.prefix(count)) }
                }), in: 0...10).fixedSize().disabled(!editor.canEdit)
            }
            HStack(spacing: 12) {
                Text("On").frame(width: 45,alignment: .leading)
                Text("Filter").frame(width: 112,alignment: .leading)
                Text("Hz").frame(width: 78,alignment: .leading)
                Text("Gain").frame(maxWidth: .infinity,alignment: .leading)
                Text("dB").frame(width: 68,alignment: .leading)
                Text("Q").frame(width: 68,alignment: .leading)
            }.font(.caption).foregroundStyle(.secondary)
            VStack(spacing: 6) {
                ForEach(editor.preset.bands.indices, id: \.self) { i in
                    BandRow(index: i, band: $editor.preset.bands[i]).frame(height: 26)
                }
            }
            .padding(.vertical, 3)
            .frame(maxHeight: .infinity, alignment: .top)
            .disabled(!editor.canEdit)
            if let validation = editor.validation { Text(validation).font(.caption).foregroundStyle(.red).textSelection(.enabled) }
            Text(editor.notice).font(.caption).foregroundStyle(.secondary).textSelection(.enabled)
        }
        .padding(22).frame(minWidth: 800, idealWidth: 850, minHeight: 860, idealHeight: 900)
        .onChange(of: bluetooth.devices.map(\.identifier)) { _, identifiers in
            if let deviceID, identifiers.contains(deviceID) { return }
            deviceID = identifiers.count == 1 ? identifiers.first : nil
        }
        .onChange(of: bluetooth.connected) { _,value in
            if value { editor.connected() }
            else { editor.disconnected() }
        }
        .sheet(isPresented: $showSaveAs) {
            VStack(alignment: .leading, spacing: 16) {
                Text("Save Preset As").font(.headline)
                Picker("Slot", selection: $saveSlot) {
                    ForEach(0..<8) { slot in Text(editor.slotTitle(slot)).tag(slot) }
                }
                TextField("Name", text: $saveName).textFieldStyle(.roundedBorder)
                Text("Names must fit 15 UTF-8 bytes. Saving replaces the selected slot and makes it the startup profile.")
                    .font(.caption).foregroundStyle(.secondary)
                HStack {
                    Spacer()
                    Button("Cancel", role: .cancel) { showSaveAs = false }.keyboardShortcut(.cancelAction)
                    Button("Save") {
                        showSaveAs = false
                        editor.saveAs(slot: saveSlot, name: saveName)
                    }.keyboardShortcut(.defaultAction).disabled(!saveNameValid || !editor.canSave)
                }
            }.padding(22).frame(width: 380)
        }
        .alert("PEQ Remote", isPresented: Binding(get: { editor.error != nil }, set: { if !$0 { editor.error = nil } })) {
            Button("OK") { editor.error = nil }
        } message: { Text(editor.error ?? "") }
    }
}

@main
struct PEQRemoteApp: App {
    @StateObject private var bluetooth: BluetoothEQ
    @StateObject private var editor: Editor
    init() {
        let receiver = BluetoothEQ()
        _bluetooth = StateObject(wrappedValue: receiver)
        _editor = StateObject(wrappedValue: Editor(receiver: receiver))
    }
    var body: some Scene {
        WindowGroup { ContentView(editor: editor, bluetooth: bluetooth) }
            .defaultSize(width: 850, height: 900)
            .commands { CommandGroup(replacing: .newItem) {} }
    }
}
