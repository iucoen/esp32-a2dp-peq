import Foundation

struct EQError: LocalizedError {
    let message: String
    init(_ message: String) { self.message = message }
    var errorDescription: String? { message }
}

enum FilterKind: String, Codable, CaseIterable {
    case PK, LS, HS, LP, HP
    var title: String {
        switch self {
        case .PK: return "Peaking"
        case .LS: return "Low shelf"
        case .HS: return "High shelf"
        case .LP: return "Low pass"
        case .HP: return "High pass"
        }
    }
    var hasGain: Bool { self != .LP && self != .HP }
}

struct Band: Codable, Equatable {
    var enabled = true
    var kind = FilterKind.PK
    var frequency = 1000.0
    var gain = 0.0
    var q = 1.41

    var parameterBytes: [UInt8] {
        let fc = UInt16(frequency.rounded(.towardZero))
        let quality = UInt16((q * 256).rounded(.toNearestOrEven))
        let level = UInt16(bitPattern: Int16((gain * 256).rounded(.toNearestOrEven)))
        let type: UInt8 = [.LS: 1, .PK: 2, .HS: 3, .LP: 4, .HP: 5][kind]!
        return [UInt8(fc & 255), UInt8(fc >> 8), UInt8(quality & 255), UInt8(quality >> 8),
                UInt8(level & 255), UInt8(level >> 8), type | (enabled ? 128 : 0)]
    }
    static func fromParameters(_ b: [UInt8]) throws -> Band {
        guard b.count == 7, let kind = [1: FilterKind.LS, 2: .PK, 3: .HS, 4: .LP, 5: .HP][Int(b[6] & 127)] else {
            throw EQError("This slot has coefficients only. Open its original preset file to edit parameters.")
        }
        let fc = Int(b[0]) | Int(b[1]) << 8, q = Int(b[2]) | Int(b[3]) << 8
        let gain = Int16(bitPattern: UInt16(b[4]) | UInt16(b[5]) << 8)
        let band = Band(enabled: b[6] & 128 != 0, kind: kind, frequency: Double(fc), gain: Double(gain)/256, q: Double(q)/256)
        _ = try band.coefficients()
        return band
    }
    func coefficients() throws -> [Int32] {
        guard frequency.isFinite, gain.isFinite, q.isFinite,
              frequency >= 1, frequency <= 22049, abs(gain) <= 120,
              q >= 1.0/256, q <= 65535.0/256 else { throw EQError("Frequency: 1–22049 Hz; gain: −120…120 dB; Q: 0.00390625–255.996.") }
        if !enabled { return [1 << 30, 0, 0, 0, 0] }
        // Match peq_config.py and mac-eq's float fields, including gain / 40.
        let wireGain = (gain * 256).rounded(.toNearestOrEven) / 256
        let wireQ = (q * 256).rounded(.toNearestOrEven) / 256
        let a = pow(10, Double(Float(Float(wireGain) / 40)))
        let w = 2 * Double.pi * frequency.rounded(.towardZero) / 44100
        let sn = sin(w), cs = cos(w)
        let quality = kind.hasGain ? Double(Float(wireQ)) : Double(Float(sqrt(0.5)))
        let alpha = sn / (2 * quality), beta = 2 * sqrt(a) * alpha
        let b: [Double], d: [Double]
        switch kind {
        case .PK:
            b = [1 + alpha*a, -2*cs, 1 - alpha*a]
            d = [1 + alpha/a, -2*cs, 1 - alpha/a]
        case .LP:
            b = [(1-cs)/2, 1-cs, (1-cs)/2]; d = [1+alpha, -2*cs, 1-alpha]
        case .HP:
            b = [(1+cs)/2, -(1+cs), (1+cs)/2]; d = [1+alpha, -2*cs, 1-alpha]
        case .LS:
            b = [a*((a+1)-(a-1)*cs+beta), 2*a*((a-1)-(a+1)*cs), a*((a+1)-(a-1)*cs-beta)]
            d = [(a+1)+(a-1)*cs+beta, -2*((a-1)+(a+1)*cs), (a+1)+(a-1)*cs-beta]
        case .HS:
            b = [a*((a+1)+(a-1)*cs+beta), -2*a*((a-1)+(a+1)*cs), a*((a+1)+(a-1)*cs-beta)]
            d = [(a+1)-(a-1)*cs+beta, 2*((a-1)-(a+1)*cs), (a+1)-(a-1)*cs-beta]
        }
        let result = try (b + [d[1], d[2]]).map { value -> Int32 in
            let n = value / d[0]
            let scaled = (n * 1073741824).rounded(.toNearestOrEven)
            guard n.isFinite, n >= -2, n < 2, scaled >= Double(Int32.min), scaled <= Double(Int32.max) else {
                throw EQError("Filter exceeds Q2.30 coefficient range. Reduce gain or change Q.")
            }
            return Int32(scaled)
        }
        let a1 = Int64(result[3]), a2 = Int64(result[4]), one: Int64 = 1 << 30
        guard one+a1+a2 > 0, one-a1+a2 > 0, a2 < one else {
            throw EQError("Filter is unstable after Q2.30 quantization. Change frequency or Q.")
        }
        return result
    }
}

struct Preset: Codable, Equatable {
    var name = "Live EQ"
    var preamp = -6.0
    var bands: [Band] = [31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000].map {
        Band(enabled: false, frequency: Double($0))
    }
    func wire() throws -> WireProfile {
        guard name.utf8.count <= 15, !name.contains("\0") else { throw EQError("Profile name must fit 15 UTF-8 bytes.") }
        guard bands.count <= 10 else { throw EQError("This editor supports at most 10 bands.") }
        guard preamp.isFinite, preamp >= -120, preamp <= 0 else { throw EQError("Preamp must be −120…0 dB.") }
        let sections = try bands.enumerated().map { index, band in
            do { return try band.coefficients() } catch { throw EQError("Band \(index+1): \(error.localizedDescription)") }
        }
        return WireProfile(name: name, preamp: min(65535, Int((65536 * pow(10, Double(Float(preamp))/20)).rounded(.toNearestOrEven))), bands: sections, parameters: bands.map { $0.parameterBytes })
    }
    var text: String {
        "Preamp: \(preamp) dB\n" + bands.enumerated().map { i, b in
            "Filter \(i+1): \(b.enabled ? "ON" : "OFF") \(b.kind.rawValue) Fc \(Int(b.frequency)) Hz Gain \(b.gain) dB Q \(b.q)"
        }.joined(separator: "\n") + "\n"
    }
    static func parse(_ text: String, name: String) throws -> Preset {
        var preset = Preset(name: String(name.prefix(15)), preamp: 0, bands: [])
        while preset.name.utf8.count > 15 { preset.name.removeLast() }
        var found = false
        for (index, line) in text.replacingOccurrences(of: "\u{feff}", with: "").components(separatedBy: .newlines).enumerated() {
            let parts = line.components(separatedBy: ":")
            let head = parts[0].split(whereSeparator: { $0.isWhitespace }).first?.lowercased()
            guard head == "preamp" || head == "filter" else { continue }
            do {
                guard parts.count >= 2 else { throw EQError("Missing colon.") }
                var tokens = parts[1].split(whereSeparator: { $0.isWhitespace }).map(String.init)
                func pop() throws -> String {
                    guard !tokens.isEmpty else { throw EQError("Missing filter parameter.") }
                    return tokens.removeFirst()
                }
                func skip(_ word: String) { if tokens.first?.uppercased() == word.uppercased() { tokens.removeFirst() } }
                func number() throws -> Double {
                    let token = try pop()
                    guard let value = Double(token), value.isFinite else { throw EQError("Invalid number: \(token)") }
                    return value
                }
                found = true
                if head == "preamp" { preset.preamp = try number(); continue }
                guard preset.bands.count < 10 else { throw EQError("This editor supports at most 10 bands; no bands were imported.") }
                var band = Band()
                if tokens.first?.uppercased() == "OFF" { band.enabled = false; tokens.removeFirst() }
                else { skip("ON") }
                let aliases = ["PEAKING":"PK", "LOW_PASS":"LP", "HIGH_PASS":"HP", "LSC":"LS", "LOW_SHELF":"LS", "HSC":"HS", "HIGH_SHELF":"HS"]
                let kind = try pop().uppercased()
                guard let type = FilterKind(rawValue: aliases[kind] ?? kind) else { throw EQError("Unsupported filter: \(kind)") }
                band.kind = type
                skip("Fc"); band.frequency = min(22049, try number().rounded(.towardZero)); skip("Hz")
                if type.hasGain {
                    skip("Gain"); band.gain = try number(); skip("dB"); skip("Q"); band.q = try number()
                } else { band.q = Double(Float(sqrt(0.5))) }
                preset.bands.append(band)
            } catch { throw EQError("Line \(index+1): \(error.localizedDescription)") }
        }
        guard found else { throw EQError("No Preamp: or Filter: directives found.") }
        _ = try preset.wire()
        return preset
    }
}

struct WireProfile: Codable, Equatable {
    var name: String
    var preamp: Int
    var bands: [[Int32]]
    var parameters: [[UInt8]] = []
    func editablePreset() throws -> Preset {
        guard bands.count <= 10 else { throw EQError("This profile has more than 10 bands and cannot be edited in this app.") }
        guard parameters.count == bands.count else { throw EQError("This profile is missing editable parameters. Import its original preset to edit it.") }
        return try Preset(name: name, preamp: max(-120, preampDB), bands: parameters.map(Band.fromParameters))
    }
    var sections: [Data] { bands.map { section in
        var data = Data()
        for value in section { var n = value.littleEndian; withUnsafeBytes(of: &n) { data.append(contentsOf: $0) } }
        return data
    } }
    func response(at frequency: Double, filters: Bool = true) -> Double {
        guard filters else { return 0 }
        let w = 2 * Double.pi * frequency / 44100
        return bands.reduce(0) { db, raw in
            let c = raw.map { Double($0) / 1073741824 }
            let nr = c[0]+c[1]*cos(w)+c[2]*cos(2*w), ni = -c[1]*sin(w)-c[2]*sin(2*w)
            let dr = 1+c[3]*cos(w)+c[4]*cos(2*w), di = -c[3]*sin(w)-c[4]*sin(2*w)
            return db + 20*log10(max(1e-30, hypot(nr,ni))/max(1e-30,hypot(dr,di)))
        }
    }
    var preampDB: Double { 20*log10(max(1e-30, Double(preamp)/65536)) }
}

struct ReceiverStatus: Equatable {
    var version: UInt8
    var selected: UInt8
    var occupied: UInt8
    var filters: Bool
    var eligible: Bool
    var ramLoaded: Bool
    var rate: UInt32
    var desired: UInt32
    var applied: UInt32
    var selection: String { selected == 254 ? "RAM preview" : selected == 255 ? "Bypass" : "Slot \(selected + 1)" }
    static func decode(_ data: Data) throws -> ReceiverStatus {
        let b = Array(data)
        guard b.count == 20, b[0] == 4 else { throw EQError("Protocol 4 firmware is required. Rebuild and flash this project before connecting.") }
        func u32(_ i: Int) -> UInt32 { (0..<4).reduce(0) { $0 | UInt32(b[i+$1]) << ($1*8) } }
        return ReceiverStatus(version: b[0], selected: b[3], occupied: b[7], filters: b[6]&2 != 0,
                              eligible: b[6]&1 != 0, ramLoaded: b[6]&4 != 0, rate: u32(8), desired: u32(12), applied: u32(16))
    }
}
