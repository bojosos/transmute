// Project-authored Swift workload for libswiftFoundation's value types and
// libswiftObjectiveC: Notification bridging, NotificationCenter's and Timer's
// publishers, CharacterSet and the String conveniences, UUID, URL and
// URLComponents, IndexSet, JSON coding, key-value observing, Data's files,
// NSNumber bridging, NSSet iteration, os_log, Selector and NSObject hashing.

import Combine
import Foundation
import os

// Swift allocates these outside NSObject's allocation path. NSHashTable
// must use their own weak retain operation and observe their destruction.
final class SwiftOwner {}

@inline(never) func addTemporaryOwner(to table: NSHashTable<SwiftOwner>) {
    let owner = SwiftOwner()
    table.add(owner)
}

final class Thermostat: NSObject {
    @objc dynamic var temperature = 20

    override init() { super.init() }
}

struct Settings: Codable, Equatable {
    var name: String
    var level: Int
    var ratio: Double
    var tags: [String]
    var id: UUID
    var stamp: Date
    var blob: Data
    var note: String?
}

enum SampleFailure: CustomNSError {
    case failed
    static var errorDomain: String { "com.alchemy.test" }
    var errorCode: Int { 42 }
}

struct Report: Encodable {
    let downloadURLString: String
    let _responseCode_: Int
    let itemCounts: [String: Int]
}

@main
struct SwiftFoundation {
    static func checkSetIteration() {
        // Swift's deferred NSSet writes borrowed references into the iterator's
        // buffer. Use more than one batch and exercise early exit on a failed cast.
        let expected = Set((0..<11).map { "member-\($0)" })
        let source = expected._bridgeToObjectiveC()
        var strings: Set<String>?
        var numbers: Set<Int>? = [0]
        let accepted = Set<String>._conditionallyBridgeFromObjectiveC(source, result: &strings)
        let rejected = !Set<Int>._conditionallyBridgeFromObjectiveC(source, result: &numbers)
        print("set bridge", accepted, strings == expected, rejected, numbers == nil)

        // Copy an iterator partway through its first batch, then exhaust each
        // copy independently. Neither may keep a pointer into the other's slots.
        var iterator = source.makeIterator()
        let first = iterator.next() as! String
        var copy = iterator
        func collect(_ iterator: inout NSFastEnumerationIterator) -> Set<String> {
            var members = Set([first])
            while let element = iterator.next() { members.insert(element as! String) }
            return members
        }
        print("set iteration", collect(&iterator) == expected, collect(&copy) == expected)
    }

    static func main() {
        let name = NSNotificationName(rawValue: "AlchemyPing"._bridgeToObjectiveC())
        let note = Notification(name: name, object: nil, userInfo: ["count": 3])
        let back = Notification._unconditionallyBridgeFromObjectiveC(note._bridgeToObjectiveC())
        print("notification", String._unconditionallyBridgeFromObjectiveC(back.name.rawValue), back.userInfo?["count"] as? Int ?? -1,
              back == note)

        let center = NSNotificationCenter.default
        var received = [String]()
        let subscription = center.publisher(for: name).sink { received.append(String._unconditionallyBridgeFromObjectiveC($0.name.rawValue)) }
        center.post(note)
        center.post(Notification(name: name))
        subscription.cancel()
        center.post(note)
        print("publisher", received)
        checkSetIteration()

        var ticks = 0
        let timer = NSTimer.publish(every: 0.05, on: NSRunLoop.current, in: .defaultRunLoopMode).autoconnect().sink { _ in ticks += 1 }
        NSRunLoop.current.run(until: Date(timeIntervalSinceNow: 0.4)._bridgeToObjectiveC())
        timer.cancel()
        print("timer", ticks >= 2)

        print("trim", "[\("  hello world \n".trimmingCharacters(in: .whitespacesAndNewlines))]")
        print("split", "a, b;c".components(separatedBy: CharacterSet(charactersIn: ",; ")).filter { !$0.isEmpty })
        print("percent", "a b&c".addingPercentEncoding(withAllowedCharacters: .urlQueryAllowed) ?? "nil")
        print("format", String(format: "%d-%@-%.2f", 7, "x", 1.5))
        print("case", "hello world".capitalized, "abc".caseInsensitiveCompare("ABC") == .orderedSame)
        print("replace", "a-b-c".replacingOccurrences(of: "-", with: "+"))
        let part = "abc-prefix:part:tail".dropFirst(4)
        let piece = part.range(of: "PART", options: .caseInsensitive).map { String(part[$0]) }
        print("search", piece ?? "missing", part.commonPrefix(with: "prefixes"), part.components(separatedBy: ":"),
              "file2".localizedStandardCompare("file10") == .orderedAscending,
              "abc".compare("ABC", options: .caseInsensitive) == .orderedSame,
              CharacterSet.punctuationCharacters.contains("!"))
        let failure: Error = SampleFailure.failed
        print("custom error", failure._domain, failure._code, SampleFailure.failed.errorUserInfo.isEmpty)
        let winter = Date(timeIntervalSinceReferenceDate: 0)
        let summer = Date(timeIntervalSinceReferenceDate: 15638400)
        let sofia = TimeZone(identifier: "Europe/Sofia")!
        print("zone", sofia.identifier, sofia.secondsFromGMT(for: winter), sofia.secondsFromGMT(for: summer),
              sofia.isDaylightSavingTime(for: summer), TimeZone(identifier: "Not/AZone") == nil, summer > winter)
        print("identifiers", TimeZone.knownTimeZoneIdentifiers.contains("Europe/Sofia"),
              TimeZone(abbreviation: "PST") != nil, TimeZone.abbreviationDictionary["PST"] != nil,
              !TimeZone.current.identifier.isEmpty, !Locale.availableIdentifiers.isEmpty)
        let text = "h\u{E9}llo"
        let range = NSRange(text.index(after: text.startIndex) ..< text.endIndex, in: text)
        print("range", range.location, range.length, Range(NSRange(location: 1, length: 2), in: text).map { String(text[$0]) } ?? "nil")

        let uuid = UUID(uuidString: "e621e1f8-c36c-495a-93fc-0c247a3e6e5f")!
        let fresh = UUID()
        print("uuid", uuid.uuidString, fresh != UUID(), fresh.uuidString.count, UUID(uuidString: "nope") == nil)

        let url = URL(string: "https://example.com/a/b?x=1&y=two#frag")!
        let relative = URL(string: "drafts/item?view=1#title")
        print("reference", relative?.absoluteString ?? "nil", relative?.path ?? "nil",
              relative?.scheme == nil, relative?.isFileURL == false)
        var ancestor = URL(fileURLWithPath: ".", isDirectory: true)
        while ancestor.pathComponents.count > 1 {
            let parent = ancestor.deletingLastPathComponent()
            if parent.pathComponents.count >= ancestor.pathComponents.count {
                print("unexpected parent", ancestor.path, parent.path)
                break
            }
            ancestor = parent
        }
        print("root", ancestor.path, ancestor.deletingLastPathComponent().path == ancestor.path)
        let volumes = URL(fileURLWithPath: "/Volumes", isDirectory: true)
        let candidate = volumes.appendingPathComponent(".alchemy-config")
        print("candidate", candidate.path, candidate.deletingLastPathComponent().path == volumes.path)
        print("url", url.scheme ?? "", url.host ?? "", url.pathComponents, url.fragment ?? "")
        let components = URLComponents(url: url, resolvingAgainstBaseURL: false)!
        print("query", components.queryItems?.map { "\($0.name)=\($0.value ?? "")" } ?? [])

        var indexes = IndexSet(integersIn: 1 ..< 4)
        indexes.insert(7)
        indexes.remove(2)
        print("indexset", Array(indexes), indexes.count, indexes.contains(3))

        let settings = Settings(name: "pika \"one\"", level: 3, ratio: 0.25, tags: ["a", "b/c"], id: uuid,
                                stamp: Date(timeIntervalSinceReferenceDate: 86400), blob: Data([1, 2, 255]), note: nil)
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        let json = try! encoder.encode(settings)
        print("json", String(data: json, encoding: .utf8)!)
        print("roundtrip", (try? JSONDecoder().decode(Settings.self, from: json)) == settings)
        encoder.keyEncodingStrategy = .convertToSnakeCase
        let report = Report(downloadURLString: "a", _responseCode_: 200, itemCounts: ["userID": 3])
        print("keys", String(data: try! encoder.encode(report), encoding: .utf8)!)
        do {
            _ = try JSONDecoder().decode(Settings.self, from: Data("{\"name\": 1}".utf8))
        } catch let DecodingError.typeMismatch(type, _) {
            print("mismatch", type)
        } catch {
            print("unexpected", error)
        }

        let thermostat = Thermostat()
        var changes = [String]()
        let observation = thermostat.observe(\.temperature, options: [.old, .new]) { _, change in
            changes.append("\(change.oldValue ?? -1)->\(change.newValue ?? -1)")
        }
        // The change notifications come from willChangeValue/didChangeValue(for:), the path compiled apps use
        // around their own setters.
        for value in [25, 30] {
            thermostat.willChangeValue(for: \.temperature)
            thermostat.temperature = value
            thermostat.didChangeValue(for: \.temperature)
        }
        observation.invalidate()
        thermostat.willChangeValue(for: \.temperature)
        thermostat.temperature = 1
        thermostat.didChangeValue(for: \.temperature)
        print("kvo", changes)

        let owners = NSHashTable<SwiftOwner>.weakObjects()
        addTemporaryOwner(to: owners)
        let cleared = owners.count == 0
        let live = SwiftOwner()
        owners.add(live)
        print("weak", cleared, owners.anyObject === live, owners.contains(live))
        owners.removeAllObjects()

        let file = URL(fileURLWithPath: "/tmp/alchemy-swift-foundation.bin")
        try! Data([1, 2, 3]).write(to: file)
        print("data", Array(try! Data(contentsOf: file)))
        let source = Data((0 ..< 24).map { UInt8($0) })
        var slice = source[5 ..< 10]
        slice.append(contentsOf: [77, 78])
        slice.replaceSubrange(6 ..< 8, with: [51, 52, 53])
        let buffer = UnsafeMutableBufferPointer<UInt8>.allocate(capacity: 3)
        var (rest, copied) = slice._copyContents(initializing: buffer)
        print("slice", slice.startIndex, Array(slice), source[6], copied, Array(buffer), rest.next() ?? 0)
        buffer.deinitialize()
        buffer.deallocate()
        var empty = source[8 ..< 8]
        empty.append(contentsOf: [9, 10])
        print("slice bounds", empty.startIndex, Array(empty), Array(Data(count: 4)))
        let resource = try! file.resourceValues(forKeys: [.pathKey, .isDirectoryKey, .isRegularFileKey,
                                                           .isAliasFileKey, .isSymbolicLinkKey])
        print("file", file.pathExtension, resource.path == file.path, resource.isRegularFile == true,
              resource.isDirectory == false, resource.isAliasFile == false, resource.isSymbolicLink == false,
              resource.creationDate == nil)
        let metadata = try! file.resourceValues(forKeys: [.fileSizeKey, .nameKey, .creationDateKey, .contentModificationDateKey])
        print("metadata", metadata.fileSize == 3, metadata.name == file.lastPathComponent,
              metadata.creationDate != nil, metadata.contentModificationDate != nil)
        var sibling = URL(fileURLWithPath: "other.txt", relativeTo: file.deletingLastPathComponent())
        sibling.deleteLastPathComponent()
        sibling.appendPathComponent(file.lastPathComponent)
        let encoded = try! JSONEncoder().encode(sibling)
        print("relative", sibling.standardizedFileURL.path == file.path,
              (try! JSONDecoder().decode(URL.self, from: encoded)).path == file.path)
        try! Data([0xef, 0xbb, 0xbf, 0xc3, 0xa9]).write(to: file)
        let utf8 = try? String(contentsOf: file)
        try! Data([0xff, 0xfe, 0xc0, 0x03]).write(to: file)
        let utf16 = try? String(contentsOf: file)
        try! Data([0, 0, 0xfe, 0xff, 0, 1, 0xf6, 0x80]).write(to: file)
        let utf32 = try? String(contentsOf: file)
        try! Data([0x61, 0xc3]).write(to: file)
        print("encoding", utf8 == "\u{e9}", utf16 == "\u{3c0}", utf32 == "\u{1f680}",
              (try? String(contentsOf: file, encoding: .utf8)) == nil)

        print("number", 42._bridgeToObjectiveC().integerValue, true._bridgeToObjectiveC().boolValue, 1.5._bridgeToObjectiveC().doubleValue)

        os_log(.default, "swift_foundation %d %@", 1, "logged")
        os_log("swift_foundation default")

        let object: NSObject = NSObject()
        print("objc", Selector(("description")), Selector(("a:")) == Selector(("a:")), Set([object, object]).count, object == object)
        print("done")
    }
}
