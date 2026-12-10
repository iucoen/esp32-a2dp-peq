import Foundation

@main
struct ModelTests {
    static func main() throws {
        // Cross-language fixtures are supplied by test_macos_peq.py.
        if CommandLine.arguments.count > 1 {
            let source = try String(contentsOfFile: CommandLine.arguments[1], encoding: .utf8)
            let preset = try Preset.parse(source, name: "Fixture")
            let encoder = JSONEncoder(); encoder.outputFormatting = [.sortedKeys]
            print(String(decoding: try encoder.encode(preset.wire()), as: UTF8.self))
            return
        }
        let flat = try Preset().wire()
        precondition(flat.bands.count == 10 && flat.bands.allSatisfy { $0 == [1<<30,0,0,0,0] })
        precondition(abs(flat.response(at: 1000)) < 1e-9)
        for kind in FilterKind.allCases {
            let b = Band(enabled: false, kind: kind, frequency: 1800, gain: -4.25, q: 1.25)
            let decoded = try Band.fromParameters(b.parameterBytes)
            precondition(decoded == b)
        }
        let peak = try Preset(name: "Peak", preamp: -6, bands: [Band(frequency: 1000, gain: 4, q: 1)]).wire()
        precondition(abs(peak.response(at: 1000)-4) < 0.001)
        precondition(peak.sections[0].count == 20 && peak.parameters[0].count == 7)
        let off = try Band(enabled: false, gain: 120).coefficients()
        precondition(off == [1<<30,0,0,0,0])
        var failures = 0
        for bad in [Preset(name: "éééééééé"), Preset(preamp: 1), Preset(bands: Array(repeating: Band(), count: 11)), Preset(bands: [Band(frequency: 0)]), Preset(bands: [Band(q: 0)]), Preset(bands: [Band(kind: .HS, frequency: 1000, gain: 120)])] {
            do { _ = try bad.wire() } catch { failures += 1 }
        }
        precondition(failures == 6)
        do {
            _ = try Preset.parse("Preamp: -6 dB\n" + Array(repeating: "Filter 1: ON PK Fc 1000 Hz Gain 0 dB Q 1", count: 11).joined(separator: "\n"), name: "Too many")
            fatalError("Eleven bands accepted")
        } catch {}
        let p = try Preset.parse("Preamp: -6 dB\nFilter 1: OFF LS Fc 180 Hz Gain -4 dB Q 0.75\nFilter 2: ON HP Fc 30 Hz", name: "Roundtrip")
        let reparsed = try Preset.parse(p.text, name: p.name)
        precondition(reparsed == p)
        let decoded = try JSONDecoder().decode(Preset.self, from: JSONEncoder().encode(p))
        precondition(decoded == p)
        print("Swift filter design, metadata, response, validation, ten-band limit, and preset roundtrips passed")
    }
}
