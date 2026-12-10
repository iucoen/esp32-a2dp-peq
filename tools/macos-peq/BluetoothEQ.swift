import Foundation
import CoreBluetooth

@MainActor
final class BluetoothEQ: NSObject, ObservableObject, EQReceiver, @preconcurrency CBCentralManagerDelegate, @preconcurrency CBPeripheralDelegate {
    static let service = CBUUID(string: "910678a0-b346-4d19-a96c-bbec6ea6433d")
    static let controlID = CBUUID(string: "910678a1-b346-4d19-a96c-bbec6ea6433d")
    static let statusID = CBUUID(string: "910678a3-b346-4d19-a96c-bbec6ea6433d")
    static let coefficientsID = CBUUID(string: "910678a4-b346-4d19-a96c-bbec6ea6433d")
    @Published var devices: [CBPeripheral] = []
    @Published var connected = false
    @Published var connecting = false
    @Published var message = "Looking for EQ receivers…"
    @Published var status: ReceiverStatus?
    private var lastRAM: WireProfile?
    private var central: CBCentralManager!
    private var peripheral: CBPeripheral?
    var receiverName: String { peripheral?.name ?? "EQ receiver" }
    private var control: CBCharacteristic?
    private var statusChar: CBCharacteristic?
    private var coefficients: CBCharacteristic?
    private var pending: CheckedContinuation<Data, Error>?
    private var pendingID: CBUUID?
    private var pendingWrite = false
    private var timeout: Task<Void, Never>?
    private var connectionTimeout: Task<Void, Never>?

    override init() {
        super.init()
        central = CBCentralManager(delegate: self, queue: .main)
    }
    private func startDiscovery(updateMessage: Bool = true) {
        guard central.state == .poweredOn, !connected, !connecting, !central.isScanning else { return }
        devices = central.retrieveConnectedPeripherals(withServices: [Self.service])
        if updateMessage {
            message = devices.isEmpty ? "Looking for EQ receivers…" : "Choose an EQ receiver."
        }
        // Results are delivered immediately; discovery never blocks Connect.
        // Only advertisements for this project's EQ service are requested.
        central.scanForPeripherals(withServices: [Self.service])
    }
    func connect(_ device: CBPeripheral) {
        guard !connected, !connecting else { return }
        central.stopScan(); connecting = true
        peripheral = device; device.delegate = self
        message = "Connecting to \(device.name ?? "receiver")…"
        central.connect(device)
        connectionTimeout?.cancel()
        connectionTimeout = Task {
            try? await Task.sleep(nanoseconds: 15_000_000_000)
            guard !Task.isCancelled, !self.connected else { return }
            self.message = "Connection or service discovery timed out. Try reconnecting."
            self.disconnect()
        }
    }
    func disconnect() {
        if let p = peripheral { central.cancelPeripheralConnection(p) }
        clear()
        startDiscovery(updateMessage: false)
    }
    private func clear() {
        connected = false; connecting = false; status = nil; lastRAM = nil
        control = nil; statusChar = nil; coefficients = nil
        connectionTimeout?.cancel()
        finish(.failure(EQError("Receiver disconnected.")))
    }
    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        if central.state != .poweredOn {
            central.stopScan(); clear(); devices = []
            message = central.state == .unauthorized ? "Allow Bluetooth access for PEQ Remote in System Settings → Privacy & Security → Bluetooth." : "Bluetooth is unavailable or turned off."
        } else if !connected {
            startDiscovery()
        }
    }
    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral, advertisementData: [String: Any], rssi RSSI: NSNumber) {
        guard !connected, !connecting else { return }
        if !devices.contains(where: { $0.identifier == peripheral.identifier }) { devices.append(peripheral) }
        message = "Choose an EQ receiver."
    }
    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) { peripheral.discoverServices([Self.service]) }
    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        clear(); message = error?.localizedDescription ?? "Connection failed."
        startDiscovery(updateMessage: false)
    }
    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        clear(); message = error?.localizedDescription ?? "Disconnected. Local edits are retained."
        startDiscovery(updateMessage: false)
    }
    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard error == nil, let service = peripheral.services?.first(where: { $0.uuid == Self.service }) else {
            message = error?.localizedDescription ?? "EQ service not found."; disconnect(); return
        }
        peripheral.discoverCharacteristics([Self.controlID, Self.statusID, Self.coefficientsID], for: service)
    }
    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard error == nil else { message = error!.localizedDescription; disconnect(); return }
        for c in service.characteristics ?? [] {
            switch c.uuid {
            case Self.controlID: control = c
            case Self.statusID: statusChar = c
            case Self.coefficientsID: coefficients = c
            default: break
            }
        }
        guard control != nil, statusChar != nil, coefficients != nil else { message = "Receiver is missing EQ characteristics."; disconnect(); return }
        connectionTimeout?.cancel(); connecting = false; connected = true; message = "Connected to \(peripheral.name ?? "EQ receiver")."
    }
    private func finish(_ result: Result<Data, Error>) {
        timeout?.cancel(); timeout = nil
        let continuation = pending; pending = nil; pendingID = nil
        continuation?.resume(with: result)
    }
    private func exchange(_ characteristic: CBCharacteristic?, data: Data? = nil) async throws -> Data {
        guard connected, let p = peripheral, let characteristic else { throw EQError("Connect a receiver first.") }
        guard pending == nil else { throw EQError("A Bluetooth operation is already running.") }
        return try await withCheckedThrowingContinuation { continuation in
            pending = continuation; pendingID = characteristic.uuid; pendingWrite = data != nil
            timeout = Task {
                try? await Task.sleep(nanoseconds: 8_000_000_000)
                guard !Task.isCancelled else { return }
                self.finish(.failure(EQError("Bluetooth request timed out. Reconnect before retrying.")))
                self.disconnect()
            }
            if let data { p.writeValue(data, for: characteristic, type: .withResponse) }
            else { p.readValue(for: characteristic) }
        }
    }
    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic, error: Error?) {
        guard pendingWrite, pendingID == characteristic.uuid else { return }
        if let error { finish(.failure(error)) } else { finish(.success(Data())) }
    }
    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard !pendingWrite, pendingID == characteristic.uuid else { return }
        if let error { finish(.failure(error)) } else { finish(.success(characteristic.value ?? Data())) }
    }
    func command(_ bytes: [UInt8]) async throws {
        guard status?.version == 4 else { throw EQError("Protocol 4 firmware is required.") }
        _ = try await exchange(control, data: Data(bytes))
    }
    func refresh() async throws {
        let data = try await exchange(statusChar)
        do {
            let updated = try ReceiverStatus.decode(data)
            if status != updated { status = updated }
        }
        catch { disconnect(); throw error }
    }
    func loadRAM(_ slot: UInt8) async throws {
        try await command([1,slot]); lastRAM = nil
        try await refresh()
    }
    func updateRAM(_ profile: WireProfile) async throws {
        guard status?.version == 4 else { throw EQError("RAM preview requires protocol v4 firmware. Rebuild and flash this project first.") }
        try await command([11])
        do {
            if status?.ramLoaded != true { try await loadRAM(255) }
            let metadata = Data([2, UInt8(profile.bands.count), UInt8(profile.preamp & 255), UInt8(profile.preamp >> 8)] + Array(profile.name.utf8))
            if lastRAM?.name != profile.name || lastRAM?.preamp != profile.preamp || lastRAM?.bands.count != profile.bands.count {
                _ = try await exchange(control, data: metadata)
            }
            for (i, section) in profile.sections.enumerated() {
                if let lastRAM, i < lastRAM.bands.count,
                   lastRAM.bands[i] == profile.bands[i], lastRAM.parameters[i] == profile.parameters[i] { continue }
                try await command([3, UInt8(i)] + profile.parameters[i])
                _ = try await exchange(coefficients, data: section)
            }
            try await command([12])
            lastRAM = profile
        } catch {
            lastRAM = nil
            try? await command([9])
            throw error
        }
    }
    func readProfile(_ slot: UInt8) async throws -> WireProfile {
        var profile = try await readSlot(slot)
        try await command([8,slot])
        let bytes = Array(try await exchange(control))
        guard bytes.count == 143, bytes[0] == 4, bytes[1] == slot, Int(bytes[2]) == profile.bands.count else { throw EQError("Invalid parameter snapshot.") }
        profile.parameters = (0..<profile.bands.count).map { i in Array(bytes[(3+i*7)..<(10+i*7)]) }
        return profile
    }
    func readSlot(_ slot: UInt8) async throws -> WireProfile {
        try await command([7,slot])
        let b = Array(try await exchange(control))
        guard b.count == 420, b[0] == 4, b[1] == slot, b[2] <= 20 else { throw EQError("Invalid profile snapshot.") }
        let name = String(decoding: b[5..<20].prefix(while: { $0 != 0 }), as: UTF8.self)
        let sections: [[Int32]] = (0..<Int(b[2])).map { i in
            (0..<5).map { j in
                let start = 20+i*20+j*4
                let n = (0..<4).reduce(UInt32(0)) { $0 | UInt32(b[start+$1]) << ($1*8) }
                return Int32(bitPattern: n)
            }
        }
        return WireProfile(name: name, preamp: Int(b[3]) | Int(b[4])<<8, bands: sections)
    }
}
