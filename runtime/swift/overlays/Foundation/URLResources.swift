// File URL construction, coding and resource queries over Alchemy's NSURL.
@_spi(Foundation) import Swift

public typealias URLResourceKey = NSURLResourceKey

extension NSURLResourceKey: Hashable {
    public static func == (lhs: Self, rhs: Self) -> Bool { lhs.rawValue.isEqual(rhs.rawValue) }
    public func hash(into hasher: inout Hasher) { hasher.combine(rawValue.hash) }
}

public struct URLResourceValues: @unchecked Sendable {
    private let values: NSDictionary
    internal init(_ values: NSDictionary) { self.values = values }

    private func number(_ key: URLResourceKey) -> NSNumber? { values.object(forKey: key.rawValue) as? NSNumber }
    private func string(_ key: URLResourceKey) -> String? {
        return (values.object(forKey: key.rawValue) as? NSString).map { String(_cocoaString: $0) }
    }
    private func date(_ key: URLResourceKey) -> Date? {
        return (values.object(forKey: key.rawValue) as? NSDate).map { Date._unconditionallyBridgeFromObjectiveC($0) }
    }
    public var name: String? { string(.nameKey) }
    public var path: String? { string(.pathKey) }
    public var isRegularFile: Bool? { number(.isRegularFileKey)?.boolValue }
    public var isDirectory: Bool? { number(.isDirectoryKey)?.boolValue }
    public var isSymbolicLink: Bool? { number(.isSymbolicLinkKey)?.boolValue }
    public var isAliasFile: Bool? { number(.isAliasFileKey)?.boolValue }
    public var fileSize: Int? { number(.fileSizeKey)?.integerValue }
    public var creationDate: Date? { date(.creationDateKey) }
    public var contentModificationDate: Date? { date(.contentModificationDateKey) }
}

extension URL {
    public typealias BookmarkResolutionOptions = NSURLBookmarkResolutionOptions

    public init(fileURLWithPath path: __shared String, isDirectory: Bool) {
        _url = NSURL(fileURLWithPath: path._bridgeToObjectiveC(), isDirectory: isDirectory)
    }

    public init(fileURLWithPath path: __shared String, relativeTo base: __shared URL?) {
        _url = NSURL(fileURLWithPath: path._bridgeToObjectiveC(), relativeTo: base?._url)
    }

    public init(fileURLWithPath path: __shared String, isDirectory: Bool, relativeTo base: __shared URL?) {
        _url = NSURL(fileURLWithPath: path._bridgeToObjectiveC(), isDirectory: isDirectory, relativeTo: base?._url)
    }

    public init(resolvingAliasFileAt url: __shared URL, options: BookmarkResolutionOptions = []) throws {
        _url = try NSURL._resolveAlias(at: url._url, options: options)
    }

    public var absoluteURL: URL { URL(_reference: _url.absolute) }
    public var relativePath: String { _url.relativePath.map { String(_cocoaString: $0) } ?? "" }
    public var pathExtension: String { _url.pathExtension.map { String(_cocoaString: $0) } ?? "" }
    public var standardized: URL { _url.standardized.map { URL(_reference: $0) } ?? self }
    public var standardizedFileURL: URL { _url.standardizingPath.map { URL(_reference: $0) } ?? self }
    public func resolvingSymlinksInPath() -> URL {
        return _url.resolvingSymlinksInPath.map { URL(_reference: $0) } ?? self
    }
    public mutating func appendPathComponent(_ component: String) { self = appendingPathComponent(component) }
    public mutating func deleteLastPathComponent() { self = deletingLastPathComponent() }

    public func resourceValues(forKeys keys: Set<URLResourceKey>) throws -> URLResourceValues {
        let names = keys.map { $0.rawValue }._bridgeToObjectiveC()
        return URLResourceValues(try _url._resourceValues(forKeys: names))
    }
}

extension URL: Codable {
    private enum CodingKeys: String, CodingKey { case relative, base }

    public func encode(to encoder: Encoder) throws {
        var values = encoder.container(keyedBy: CodingKeys.self)
        try values.encode(absoluteString, forKey: .relative)
    }

    public init(from decoder: Decoder) throws {
        let values = try decoder.container(keyedBy: CodingKeys.self)
        let text = try values.decode(String.self, forKey: .relative)
        if let base = try values.decodeIfPresent(URL.self, forKey: .base), base.isFileURL, !text.hasPrefix("file:") {
            self.init(fileURLWithPath: text, relativeTo: base)
        } else if let url = URL(string: text) {
            self = url
        } else {
            throw DecodingError.dataCorruptedError(forKey: .relative, in: values, debugDescription: "Invalid URL")
        }
    }
}
