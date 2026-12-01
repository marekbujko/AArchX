import Foundation

let greeting = Data("hello swift".utf8)
print("data", greeting.count, greeting.base64EncodedString(),
      greeting.map { String($0) }.prefix(3).joined(separator: ","))

var sevens = Data(repeating: 7, count: 4)
sevens.append(contentsOf: [1, 2])
print(Array(sevens), sevens.firstIndex(of: 1) ?? -1, sevens.subdata(in: 1..<3).count)

var copied = [UInt8](repeating: 0, count: 5)
greeting.copyBytes(to: &copied, count: 5)
print(String(decoding: copied, as: UTF8.self), Data(copied) == greeting.prefix(5))

if let decoded = Data(base64Encoded: "b2NlcnogcnVucyBpdA==") {
    print(String(decoding: decoded, as: UTF8.self), decoded.count)
}
