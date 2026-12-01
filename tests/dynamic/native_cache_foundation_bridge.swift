import Foundation

let letters = ["b", "a", "c"] as NSArray
print(letters.count, letters.firstObject as! String)

let failure = NSError(domain: "d", code: 5, userInfo: [NSLocalizedDescriptionKey: "boom"])
print((failure as Error).localizedDescription, failure.code)

let text = "Grüße, 世界"
let utf16 = text.data(using: .utf16LittleEndian)!
print(utf16.count, utf16.prefix(4).map { $0 })
print(String(data: utf16, encoding: .utf16LittleEndian)! == text)
print(text.data(using: .isoLatin1) == nil, "Grüße".data(using: .isoLatin1)!.count)
print(text.lengthOfBytes(using: .utf8), text.utf16.count)
print(String(data: Data([0x47, 0x72, 0xfc]), encoding: .isoLatin1)!)
print(text.canBeConverted(to: .ascii))

let name = Notification.Name("probe")
let token = NotificationCenter.default.addObserver(forName: name, object: nil, queue: nil) { note in
    print("note", note.name.rawValue)
}
NotificationCenter.default.post(name: name, object: nil)
NotificationCenter.default.removeObserver(token)

let address = URL(string: "https://example.com/a/b?c=d")!
print(address.host ?? "none", address.path, address.query ?? "none")
