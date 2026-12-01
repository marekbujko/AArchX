// Pins string literals bridged to NSString under the guest Foundation overlay.
// The guest Swift runtime bridges a literal longer than a small string by
// asking NSIndirectTaggedPointerString for a tagged pointer, and the native
// class answered in arm64's format, which x86_64 Swift misreads about half
// the time.  Native mode hides that class from the guest, so the runtime
// makes a string object of its own.  Everything below is read through methods
// that object implements itself, so the test does not depend on how much of
// NSString native Foundation can use on a guest string object.  No literal
// here is short enough to be a small string: the runtime bridges those through
// a native CFString, which can be an arm64 tagged pointer of the ordinary kind.
import Foundation

let path = "/usr/lib/libSystem.B.dylib" as NSString
print("length", path.length)
print("ends", path.character(at: 0), path.character(at: path.length - 1))
let back = path as String
print("back", back == "/usr/lib/libSystem.B.dylib", back.count)

let literals = [
    "a literal that is longer than fifteen bytes",
    "another literal, also long enough to be large",
]
for literal in literals {
    let object = literal as NSString
    print(object.length, (object as String).uppercased())
}
