// Pins the guest Foundation overlay when OCERZ_SWIFT_FOUNDATION_OVERLAY=1:
// the NSString, Data and Date calls below are Swift symbols whose x86_64
// implementations live in /usr/lib/swift/libswiftFoundation.dylib, which
// native mode must load from runtime/guest instead of binding
// Foundation.framework's API stubs.
import Foundation

let nsString = "hello" as NSString
print("nsstring", nsString.length)

let data = Data("abc".utf8)
print("data", data.count, String(data: data, encoding: .utf8) ?? "")

let date = Date(timeIntervalSince1970: 123.5)
print("date", date.timeIntervalSince1970)
