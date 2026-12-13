import Foundation
import Combine
import ObjectiveC

// Keep View's protocol requirements intact. The host opens a custom view's
// body normally, but leaves with Body == Never are consumed by their renderer.
internal protocol _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout]
}

internal final class _HostAction: NSObject {
    let invoke: () -> Void
    init(_ invoke: @escaping () -> Void) { self.invoke = invoke; super.init() }
    @objc(alchemyInvoke:) func perform(_ sender: AnyObject) { invoke() }
}

internal final class _HostGraph {
    var invalidate: (() -> Void)?
    var actions: [_HostAction] = []
    var subscriptions: [AnyCancellable] = []
    var state: [[AnyHashable]: Any] = [:]
    var used: Set<[AnyHashable]> = []
    private var updating = false
    private var afterMount: [() -> Void] = []
    private var deliveringChanges = false
    private var deferredRefresh = false

    func render<V: View>(_ root: V) -> _HostedLayout {
        precondition(!updating, "SwiftUI: state changed while evaluating body")
        updating = true
        actions.removeAll(keepingCapacity: true)
        subscriptions.removeAll(keepingCapacity: true)
        used.removeAll(keepingCapacity: true)
        let context = _HostContext(graph: self)
        let result = _HostedLayout.stack(context.expand(root))
        if state.count != used.count { state = state.filter { used.contains($0.key) } }
        updating = false
        return result
    }

    func action(_ perform: @escaping () -> Void) -> _HostAction {
        let target = _HostAction { [weak self] in
            guard let graph = self else { return }
            // A button can update several state properties. Replace the
            // controls once, only after the action returns.
            graph.updating = true
            perform()
            graph.updating = false
            graph.invalidate?()
        }
        actions.append(target)
        return target
    }

    func changed() {
        guard !updating else { return }
        if !deliveringChanges { invalidate?(); return }
        // A callback may write several state values. Let every observer see
        // the same completed render before requesting the next one.
        guard !deferredRefresh else { return }
        deferredRefresh = true
        Task { @MainActor [weak self] in
            self?.deferredRefresh = false
            self?.changed()
        }
    }

    func observeChange<Value: Equatable>(at path: [AnyHashable], value: Value, initial: Bool,
                                          action: @escaping (Value, Value) -> Void) {
        used.insert(path)
        if let box = state[path] as? _StateBox<Value> {
            let previous = box.value
            guard previous != value else { return }
            box.value = value
            afterMount.append { action(previous, value) }
        } else {
            state[path] = _StateBox(value)
            if initial { afterMount.append { action(value, value) } }
        }
    }

    func deliverChanges() {
        guard !afterMount.isEmpty, !deliveringChanges else { return }
        deliveringChanges = true
        while !afterMount.isEmpty {
            let callbacks = afterMount
            afterMount = []
            for callback in callbacks { callback() }
        }
        deliveringChanges = false
    }

    func observe<Object: ObservableObject>(_ object: Object) {
        // objectWillChange runs before the setter. Read the updated value
        // on the next turn of the application event loop.
        subscriptions.append(object.objectWillChange.sink { [weak self] _ in
            Task { @MainActor in self?.changed() }
        })
    }
}

internal protocol _HostedProperty {
    func install(_ context: _HostContext)
}

internal struct _HostContext {
    let graph: _HostGraph
    var path: [AnyHashable] = []
    var environment = EnvironmentValues()
    var axis: Axis?

    func child<ID: Hashable>(_ id: ID) -> Self {
        var result = self
        result.path.append(AnyHashable(id))
        return result
    }

    func expand<V: View>(_ view: V) -> [_HostedLayout] {
        if let primitive = view as? _HostPrimitive { return primitive.elements(self) }
        let scope = child(ObjectIdentifier(V.self))
        for (index, field) in Mirror(reflecting: view).children.enumerated() {
            (field.value as? _HostedProperty)?.install(scope.child(index))
        }
        if let native = view as? any NSViewRepresentable { return native.hosted(in: scope) }
        guard V.Body.self != Never.self else { fatalError("SwiftUI: unsupported primitive \(V.self)") }
        return scope.expand(view.body)
    }

    func button(_ label: any View, toggle: Bool? = nil, action: @escaping () -> Void) -> _HostedLayout {
        guard let text = label as? Text else { _alchemyUnimplemented("non-text control label") }
        let target = graph.action(action)
        let selector = sel_registerName("alchemyInvoke:")!
        let button: NSButton
        if let checked = toggle {
            button = NSButton.checkbox(withTitle: text._plain._bridgeToObjectiveC(), target: target, action: selector)
            button.state = checked ? 1 : 0
        } else {
            button = NSButton(title: text._plain._bridgeToObjectiveC(), target: target, action: selector)
        }
        button.isEnabled = environment.isEnabled
        return _HostedLayout(button)
    }
}

extension Text: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        [_HostedLayout(NSTextField.label(with: _plain._bridgeToObjectiveC()))]
    }
}

extension Image: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        AlchemySwiftUI.requireLocalLayout("Image")
        let image = NSImageView(frame: CGRect(origin: CGPoint(), size: provider.image.size))
        image.image = provider.image
        return [_HostedLayout(image)]
    }
}

extension Button: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] { [context.button(label, action: action)] }
}

extension Toggle: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        [context.button(label, toggle: isOn.wrappedValue) { isOn.wrappedValue.toggle() }]
    }
}

extension EmptyView: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] { [] }
}

extension _AnyViewBox: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] { context.expand(view) }
}

extension AnyView: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        AlchemySwiftUI.requireLocalLayout("AnyView")
        return (storage as! _HostPrimitive).elements(context)
    }
}

extension Group: _HostPrimitive where Content: View {
    func elements(_ context: _HostContext) -> [_HostedLayout] { context.expand(content) }
}

extension TupleView: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        AlchemySwiftUI.requireLocalLayout("TupleView")
        var children: [_HostedLayout] = []
        for (index, field) in Mirror(reflecting: value).children.enumerated() {
            guard let view = field.value as? any View else { _alchemyUnimplemented("non-view tuple field") }
            children += context.child(index).expand(view)
        }
        return children
    }
}

extension Optional: _HostPrimitive where Wrapped: View {
    func elements(_ context: _HostContext) -> [_HostedLayout] { map { context.expand($0) } ?? [] }
}

extension _ConditionalContent: _HostPrimitive where TrueContent: View, FalseContent: View {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        switch storage {
        case .trueContent(let view): return context.child(true).expand(view)
        case .falseContent(let view): return context.child(false).expand(view)
        }
    }
}

extension ForEach: _HostPrimitive where Content: View {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        data.flatMap { context.child($0[keyPath: idKeyPath]).expand(content($0)) }
    }
}

// Keep explicit identities and change history in the hosting graph. These
// private views back opaque results and add no fields to frozen SDK types.
internal struct _IdentifiedView<Content: View, ID: Hashable>: View, _HostPrimitive {
    let content: Content
    let id: ID
    var body: Never { _alchemyUnimplemented("View.id body") }
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        context.child(ObjectIdentifier(Self.self)).child(id).expand(content)
    }
}

internal struct _ChangeView<Content: View, Value: Equatable>: View, _HostPrimitive {
    let content: Content
    let value: Value
    let initial: Bool
    let action: (Value, Value) -> Void
    var body: Never { _alchemyUnimplemented("View.onChange body") }
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        let scope = context.child(ObjectIdentifier(Self.self))
        let children = scope.expand(content)
        scope.graph.observeChange(at: scope.path, value: value, initial: initial, action: action)
        return children
    }
}

extension HStack: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        AlchemySwiftUI.requireLocalLayout("HStack")
        var inner = context
        inner.axis = .horizontal
        return [.stack(inner.expand(_tree.content), .right,
                       alignment: Alignment(horizontal: .center, vertical: _tree.root.alignment),
                       spacing: _tree.root.spacing ?? 8)]
    }
}

extension VStack: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        AlchemySwiftUI.requireLocalLayout("VStack")
        var inner = context
        inner.axis = .vertical
        return [.stack(inner.expand(_tree.content), .down,
                       alignment: Alignment(horizontal: _tree.root.alignment, vertical: .center),
                       spacing: _tree.root.spacing ?? 8)]
    }
}

extension ZStack: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        [.stack(context.expand(_tree.content), .overlay, alignment: _tree.root.alignment)]
    }
}

extension Spacer: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        AlchemySwiftUI.requireLocalLayout("Spacer")
        let vertical = context.axis == .vertical
        let length = minLength ?? 8
        let size = CGSize(width: vertical ? 0 : length, height: vertical ? length : 0)
        return [_HostedLayout(size, views: [], flexible: vertical ? .vertical : .horizontal) { _ in }]
    }
}

extension ScrollView: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        var inner = context
        let vertical = axes.contains(.vertical)
        inner.axis = vertical ? .vertical : .horizontal
        let document = _HostedLayout.stack(inner.expand(content), vertical ? .down : .right, alignment: .topLeading)
        let frame = CGRect(origin: CGPoint(), size: document.size)
        let scroll = NSScrollView(frame: frame)
        let container = NSView(frame: frame)
        document.place(frame)
        for view in document.views { container.addSubview(view) }
        scroll.hasVerticalScroller = vertical && showsIndicators
        scroll.hasHorizontalScroller = axes.contains(.horizontal) && showsIndicators
        scroll.documentView = container
        return [_HostedLayout(document.size, views: [scroll], flexible: axes) { rect in
            scroll.frame = rect
            let top = max(0, document.size.height - rect.size.height)
            container.scroll(CGPoint(x: 0, y: top))
        }]
    }
}

extension List where SelectionValue == Never {
    public init(@ViewBuilder content: () -> Content) {
        self.content = content()
        selection = nil
    }
}

extension List: _HostPrimitive {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        guard selection == nil else { _alchemyUnimplemented("List selection") }
        return ScrollView { VStack(alignment: .leading, spacing: 4) { content } }.elements(context)
    }
}

private protocol _HostEnvironmentModifier {
    func update(_ values: inout EnvironmentValues)
}

extension _EnvironmentKeyWritingModifier: _HostEnvironmentModifier {
    func update(_ values: inout EnvironmentValues) { values[keyPath: keyPath] = value }
}

extension _EnvironmentKeyTransformModifier: _HostEnvironmentModifier {
    func update(_ values: inout EnvironmentValues) { transform(&values[keyPath: keyPath]) }
}

extension ModifiedContent: _HostPrimitive where Content: View, Modifier: ViewModifier {
    func elements(_ context: _HostContext) -> [_HostedLayout] {
        AlchemySwiftUI.requireLocalLayout("ModifiedContent")
        if let env = modifier as? _HostEnvironmentModifier {
            var inner = context
            env.update(&inner.environment)
            return inner.expand(content)
        }
        let children = context.expand(content)
        if let frame = modifier as? _FrameLayout { return children.map { $0.framed(frame) } }
        if let frame = modifier as? _FlexFrameLayout { return children.map { $0.flexibleFrame(frame) } }
        if let frame = modifier as? _FixedSizeLayout { return children.map { $0.fixedSize(frame) } }
        if let effect = modifier as? _OffsetEffect { return children.map { $0.offset(effect.offset) } }
        if let padding = modifier as? _PaddingLayout {
            return children.map { $0.padded(padding.edges, padding.insets ?? EdgeInsets(_all: 8)) }
        }
        fatalError("SwiftUI: unsupported modifier \(Modifier.self)")
    }
}
