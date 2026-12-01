import CryptoKit
import Foundation

func hex<D: Sequence>(_ bytes: D) -> String where D.Element == UInt8 {
    return bytes.map { byte in
        let digits = String(byte, radix: 16)
        return digits.count == 1 ? "0" + digits : digits
    }.joined()
}

let keyBytes: [UInt8] = (0..<32).map { UInt8($0 &* 7 &+ 3) }
let key = SymmetricKey(data: keyBytes)
let message: [UInt8] = Array("attack at dawn, bring snacks".utf8)
let associated: [UInt8] = Array("header".utf8)

do {
    let gcmNonce = try AES.GCM.Nonce(data: [UInt8](repeating: 0x24, count: 12))
    let gcmBox = try AES.GCM.seal(message, using: key, nonce: gcmNonce, authenticating: associated)
    print("gcm ciphertext", hex(gcmBox.ciphertext))
    print("gcm tag", hex(gcmBox.tag))
    print("gcm combined", gcmBox.combined.map { hex($0) } ?? "nil")
    let gcmOpened = try AES.GCM.open(gcmBox, using: key, authenticating: associated)
    print("gcm opened", String(decoding: gcmOpened, as: UTF8.self))

    let chachaNonce = try ChaChaPoly.Nonce(data: [UInt8](repeating: 0x42, count: 12))
    let chachaBox = try ChaChaPoly.seal(message, using: key, nonce: chachaNonce, authenticating: associated)
    print("chacha ciphertext", hex(chachaBox.ciphertext))
    print("chacha tag", hex(chachaBox.tag))
    print("chacha combined", hex(chachaBox.combined))
    let chachaOpened = try ChaChaPoly.open(chachaBox, using: key, authenticating: associated)
    print("chacha opened", String(decoding: chachaOpened, as: UTF8.self))

    let rebuilt = try ChaChaPoly.SealedBox(combined: chachaBox.combined)
    print("chacha rebuilt", String(decoding: try ChaChaPoly.open(rebuilt, using: key, authenticating: associated), as: UTF8.self))
} catch {
    print("error", error)
}

do {
    let wrongKey = SymmetricKey(data: [UInt8](repeating: 1, count: 32))
    let box = try ChaChaPoly.seal(message, using: key, nonce: try ChaChaPoly.Nonce(data: [UInt8](repeating: 9, count: 12)))
    _ = try ChaChaPoly.open(box, using: wrongKey)
    print("wrong key opened")
} catch let failure as CryptoKitError {
    print("wrong key refused", failure)
} catch {
    print("wrong key other error", error)
}
