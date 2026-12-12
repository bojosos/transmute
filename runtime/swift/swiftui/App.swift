// SwiftUI for Alchemy: App, Scene and Commands.

public protocol App {
    associatedtype Body: Scene
    @SceneBuilder var body: Body { get }
    init()
}

/// Opt in before even the app's stored @State properties are initialized.
/// Only for applications built entirely against Alchemy's SwiftUI module.
public protocol AlchemySourceApp: App {}

extension App {
    /// Settings stays closed until requested. A Window or WindowGroup opens
    /// its first window when the application starts.
    public static func main() {
        _LayoutSurvey.runIfRequested()
        if Self.self is any AlchemySourceApp.Type { AlchemySwiftUI.enableSourceLayouts() }
        let app = Self()
        let scene = app.body
        let application = NSApplication.shared
        for child in Mirror(reflecting: app).children {
            if let adaptor = child.value as? _ApplicationDelegateAdaptorProtocol {
                application.delegate = adaptor._delegate
            }
        }
        let window = (scene as? _InitialWindow)?.openWindow()
        withExtendedLifetime((app, scene, window)) { application.run() }
    }
}

private protocol _InitialWindow {
    func openWindow() -> NSWindow?
}

private func _makeWindow<Content: View>(_ title: String, _ view: Content) -> NSWindow {
    let host = NSHostingView(rootView: view)
    var size = host.intrinsicContentSize
    if size.width <= 0 { size.width = 480 }
    if size.height <= 0 { size.height = 320 }
    // Titled, closable, miniaturizable and resizable, buffered backing.
    let rect = CGRect(origin: CGPoint(x: 80, y: 80), size: size)
    let window = NSWindow(contentRect: rect, styleMask: 15, backing: 2, defer: false)
    window.setReleasedWhenClosed(false)
    window.title = title._bridgeToObjectiveC()
    window.contentView = host
    window.makeKeyAndOrderFront(nil)
    return window
}

extension Window: _InitialWindow {
    fileprivate func openWindow() -> NSWindow? { _makeWindow(title._plain, content) }
}

public struct WindowGroup<Content: View>: Scene {
    internal var content: Content
    internal var title: String
    public init(@ViewBuilder content: () -> Content) {
        self.init("", content: content)
    }
    public init<S: StringProtocol>(_ title: S, @ViewBuilder content: () -> Content) {
        self.title = String(title)
        self.content = content()
    }
    public var body: Never { _alchemyUnimplemented("WindowGroup.body") }
}

extension WindowGroup: _InitialWindow {
    fileprivate func openWindow() -> NSWindow? { _makeWindow(title, content) }
}

extension _CommandsScene: _InitialWindow {
    fileprivate func openWindow() -> NSWindow? { (scene as? _InitialWindow)?.openWindow() }
}

public protocol Scene {
    associatedtype Body: Scene
    @SceneBuilder var body: Body { get }
    static func _makeScene(scene: _GraphValue<Self>, inputs: _SceneInputs) -> _SceneOutputs
}

extension Never: Scene {}

@resultBuilder
public struct SceneBuilder {
    public static func buildBlock<Content: Scene>(_ content: Content) -> Content { content }
}

public struct Settings<Content: View>: Scene {
    internal var content: Content
    public init(@ViewBuilder content: () -> Content) { self.content = content() }
    public var body: Never { _alchemyUnimplemented("Settings.body") }
}

extension Scene {
    public func commands<Content: Commands>(@CommandsBuilder content: () -> Content) -> some Scene {
        _CommandsScene(scene: self, commands: content())
    }
}

internal struct _CommandsScene<Base: Scene, Content: Commands>: Scene {
    var scene: Base
    var commands: Content
    var body: Never { _alchemyUnimplemented("_CommandsScene.body") }
}

public protocol Commands {
    associatedtype Body: Commands
    @CommandsBuilder var body: Body { get }
    static func _makeCommands(content: _GraphValue<Self>, inputs: _CommandsInputs) -> _CommandsOutputs
    func _resolve(into resolved: inout _ResolvedCommands)
}

extension Commands {
    public static func _makeCommands(content: _GraphValue<Self>, inputs: _CommandsInputs) -> _CommandsOutputs { _CommandsOutputs() }
    public func _resolve(into resolved: inout _ResolvedCommands) {}
}

extension Never: Commands {}

@resultBuilder
public struct CommandsBuilder {
    @_alwaysEmitIntoClient public static func buildBlock<C: Commands>(_ content: C) -> C { content }
    @_alwaysEmitIntoClient public static func buildBlock<each C: Commands>(_ content: repeat each C) -> TupleCommandContent<(repeat each C)> {
        TupleCommandContent((repeat each content))
    }
}

public struct TupleCommandContent<T>: Commands {
    internal var value: T
    public init(_ value: T) { self.value = value }
    public var body: Never { _alchemyUnimplemented("TupleCommandContent.body") }
}

public struct CommandGroupPlacement {
    internal var name: String
    public static var appInfo: CommandGroupPlacement { CommandGroupPlacement(name: "appInfo") }
    public static var appSettings: CommandGroupPlacement { CommandGroupPlacement(name: "appSettings") }
    public static var help: CommandGroupPlacement { CommandGroupPlacement(name: "help") }
    public static var pasteboard: CommandGroupPlacement { CommandGroupPlacement(name: "pasteboard") }
    public static var undoRedo: CommandGroupPlacement { CommandGroupPlacement(name: "undoRedo") }
    public static var windowArrangement: CommandGroupPlacement { CommandGroupPlacement(name: "windowArrangement") }
}

public struct CommandGroup<Content: View>: Commands {
    internal enum Placement { case before, after, replacing }
    internal var placement: CommandGroupPlacement
    internal var mode: Placement
    internal var content: Content
    public init(before group: CommandGroupPlacement, @ViewBuilder addition: () -> Content) {
        placement = group; mode = .before; content = addition()
    }
    public init(after group: CommandGroupPlacement, @ViewBuilder addition: () -> Content) {
        placement = group; mode = .after; content = addition()
    }
    public init(replacing group: CommandGroupPlacement, @ViewBuilder addition: () -> Content) {
        placement = group; mode = .replacing; content = addition()
    }
    public var body: Never { _alchemyUnimplemented("CommandGroup.body") }
}

// MARK: - App delegate adaptor

@propertyWrapper
public struct NSApplicationDelegateAdaptor<DelegateType: NSObject & NSApplicationDelegate>: DynamicProperty {
    internal var delegate: DelegateType
    public init(_ delegateType: DelegateType.Type = DelegateType.self) { delegate = DelegateType() }
    public var wrappedValue: DelegateType { delegate }
}

internal protocol _ApplicationDelegateAdaptorProtocol {
    var _delegate: NSApplicationDelegate { get }
}

extension NSApplicationDelegateAdaptor: _ApplicationDelegateAdaptorProtocol {
    var _delegate: NSApplicationDelegate { delegate }
}
