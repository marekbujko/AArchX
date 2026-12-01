// Pins the guest Swift runtime's own Objective-C classes inside native Foundation when
// OCERZ_SWIFT_FOUNDATION_OVERLAY=1: a bridged string is the guest's Swift.__StringStorage, a bridged
// array, set or dictionary the guest's storage for it, and native Foundation must treat each as
// the NSString, NSArray, NSSet or NSDictionary it is, which it can only when the guest's
// __SwiftNativeNS*Base roots sit under Foundation's classes and the guest's own lookups by name
// find the guest's classes.
// Every string handed to Foundation is built at run time and is longer than fifteen bytes, so it
// stays guest storage: Foundation answers a short string with a tagged pointer, which is a
// separate problem, and native_foundation_literal covers literals.

import Foundation

func sameClass(_ a: AnyClass?, _ b: AnyClass?) -> Bool {
    guard let a = a, let b = b else { return false }
    return ObjectIdentifier(a) == ObjectIdentifier(b)
}

func built(_ parts: String...) -> String {
    var text = String()
    for part in parts { text += part }
    return text
}

let sentence = built("  the quick brown ", "fox jumps over the ", "lazy dog  ", String(repeating: "!", count: 3))
let bridged = sentence as NSString
let storageClass: AnyClass = object_getClass(bridged)!
print("bridged string is an NSString:", bridged.isKind(of: NSString.self))
print("its class found by name is itself:", sameClass(objc_lookUpClass(class_getName(storageClass)), storageClass))
print("so is NSClassFromString's:", sameClass(NSClassFromString(NSStringFromClass(storageClass)), storageClass))
var chain: [String] = []
var walk: AnyClass? = storageClass
while let current = walk {
    chain.append(String(cString: class_getName(current)))
    walk = class_getSuperclass(current)
}
print("superclasses:", chain.joined(separator: " < "))

print(sentence.replacingOccurrences(of: built("quick brown fox ", "jumps"), with: built("slow red fox ", "walks quietly")))
print("[" + sentence.trimmingCharacters(in: .whitespaces) + "]")
let needle = built("over the ", "lazy dog")
print("lazy dog at", sentence.range(of: needle).map { sentence.distance(from: sentence.startIndex, to: $0.lowerBound) } ?? -1)
print(bridged.uppercased)
print(NSString(string: built("h\u{e9}llo w\u{f6}rld, ", "a longer sentence")).uppercased)
print(String(format: built("%@ has %d ", "characters in it"), bridged, sentence.count))

let words = [built("alpha-beta-", "gamma-delta"), built("epsilon-zeta-", "eta-theta"), built("iota-kappa-", "lambda-mu")]
let wordArray = words as NSArray
print("array is an NSArray:", wordArray.isKind(of: NSArray.self), wordArray.count, wordArray.firstObject as! String)
print(wordArray.componentsJoined(by: built(" ", String(repeating: "/", count: 16), " ")))
let fromObjects = NSArray(objects: built("the first element ", "of the array"), built("the second element ", "of the array"))
print((fromObjects as! [String]).joined(separator: " + "))
let wordSet = NSSet(array: words + words)
print(wordSet.count, (wordSet as! Set<String>).sorted().joined(separator: ", "))
let swiftSet = Set(words) as NSSet
print("set is an NSSet:", swiftSet.isKind(of: NSSet.self), swiftSet.count, swiftSet.contains(words[1]))
let swiftDictionary = [words[0]: words[1], words[2]: sentence] as NSDictionary
print("dictionary is an NSDictionary:", swiftDictionary.isKind(of: NSDictionary.self), swiftDictionary.count,
      swiftDictionary.object(forKey: words[0]) as! String)

let decoded = Data(base64Encoded: built("VGhpcyBzZW50ZW5jZSB3YXMgZW5jb2RlZCBp", "biBiYXNlIHNpeHR5LWZvdXIu"))!
print(decoded.count, String(data: decoded, encoding: .utf8)!)
