// A time zone uses the same host-backed NSTimeZone as the Objective-C API.
@_spi(Foundation) import Swift

public struct TimeZone: Hashable, CustomStringConvertible, @unchecked Sendable {
    private let zone: NSTimeZone

    private init(_ zone: NSTimeZone) { self.zone = zone }

    public init?(identifier: __shared String) {
        guard let value = NSTimeZone._zone(identifier: identifier._bridgeToObjectiveC()) else { return nil }
        zone = value
    }

    public init?(abbreviation: __shared String) {
        guard let value = NSTimeZone._zone(abbreviation: abbreviation._bridgeToObjectiveC()) else { return nil }
        zone = value
    }

    public init?(secondsFromGMT seconds: Int) {
        guard let value = NSTimeZone._zone(secondsFromGMT: seconds) else { return nil }
        zone = value
    }

    public static var current: TimeZone { TimeZone(NSTimeZone._current()) }
    public static var knownTimeZoneIdentifiers: [String] {
        let names = NSTimeZone._identifiers()
        return (0 ..< names.count).map { String(_cocoaString: names.object(at: $0) as AnyObject) }
    }
    public static var abbreviationDictionary: [String: String] {
        return [String: String]._unconditionallyBridgeFromObjectiveC(NSTimeZone._abbreviations())
    }

    public var identifier: String { String(_cocoaString: zone.name) }
    public var description: String { identifier }
    public func secondsFromGMT(for date: Date = Date()) -> Int { zone.secondsFromGMT(for: date._bridgeToObjectiveC()) }
    public func abbreviation(for date: Date = Date()) -> String? {
        zone.abbreviation(for: date._bridgeToObjectiveC()).map { String(_cocoaString: $0) }
    }
    public func isDaylightSavingTime(for date: Date = Date()) -> Bool { zone.isDaylightSavingTime(for: date._bridgeToObjectiveC()) }
    public static func == (lhs: TimeZone, rhs: TimeZone) -> Bool { lhs.identifier == rhs.identifier }
    public func hash(into hasher: inout Hasher) { hasher.combine(identifier) }
}

extension TimeZone: _ObjectiveCBridgeable {
    @_semantics("convertToObjectiveC")
    public func _bridgeToObjectiveC() -> NSTimeZone { zone }
    public static func _forceBridgeFromObjectiveC(_ source: NSTimeZone, result: inout TimeZone?) {
        result = TimeZone(source)
    }
    public static func _conditionallyBridgeFromObjectiveC(_ source: NSTimeZone, result: inout TimeZone?) -> Bool {
        result = TimeZone(source)
        return true
    }
    public static func _unconditionallyBridgeFromObjectiveC(_ source: NSTimeZone?) -> TimeZone {
        return source.map(TimeZone.init) ?? .current
    }
}
