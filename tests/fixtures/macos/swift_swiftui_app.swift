// The scene installs an AppKit delegate. Mount real native controls without
// a host window and exercise AppKit target/action and a SwiftUI state update.

import SwiftUI
#if ALCHEMY_SWIFTUI_HOSTING
import Combine
#endif

final class FixtureDelegate: NSObject, NSApplicationDelegate {
    func applicationDidFinishLaunching(_ notification: NSNotification) {
        print("launched")
        print("geometry", CGPoint(x: 1, y: 2) == CGPoint(x: 1, y: 2), CGSize(width: 3, height: 4) == CGSize(width: 3, height: 5))
        print("color", CGColor.black.components ?? [], CGColor.clear.components ?? [])
        #if ALCHEMY_SWIFTUI_HOSTING
        let host = NSHostingView(rootView: Counter())
        print("mounted", host.subviews.count, host.intrinsicContentSize.width, host.intrinsicContentSize.height)
        func checkCount(_ value: String) {
            let label = host.subviews.object(at: 0) as! NSTextField
            print("label", label.stringValue.isEqual(to: value._bridgeToObjectiveC()))
        }
        checkCount("Count 0")
        (host.subviews.object(at: 1) as! NSButton).performClick(nil)
        checkCount("Count 1")
        (host.subviews.object(at: 2) as! NSButton).performClick(nil)
        print("toggle", (host.subviews.object(at: 2) as! NSButton).state)
        checkCount("Count 1")
        let label = host.subviews.object(at: 0) as! NSTextField
        let first = host.subviews.object(at: 1) as! NSButton
        let last = host.subviews.object(at: 2) as! NSButton
        print("positioned", label.frame.origin.y > first.frame.origin.y, first.frame.origin.x < last.frame.origin.x)
        let start = label.frame.origin.x
        host.frame = CGRect(origin: CGPoint(), size: CGSize(width: 288, height: 79))
        print("resized", label.frame.origin.x - start == 50)
        let list = NSHostingView(rootView: List {
            ForEach([1, 2, 3], id: \.self) { i in Text("Item \(i)") }
        }.frame(width: 88, height: 30))
        let scroll = list.subviews.object(at: 0) as! NSScrollView
        print("rows", scroll.documentView!.subviews.count, scroll.frame.size.height)
        let controller = NSHostingController(rootView: ZStack {
            Image(nsImage: NSImage(size: CGSize(width: 26, height: 17)))
            Text("Item")
        })
        print("overlay", controller.view.subviews.count)
        let events = LabelEvents()
        let labels = NSHostingView(rootView: NativeLabels(ids: [1, 2], events: events))
        let native = labels.subviews.object(at: 0) as! NSTextField
        let initialSize = native.frame.size
        labels.rootView = NativeLabels(ids: [2, 1], events: events, disabled: true)
        let moved = labels.subviews.object(at: 1) as! NSTextField
        print("native", moved === native, events.made, moved.stringValue.isEqual(to: "1:2:false"._bridgeToObjectiveC()))
        print("fitting", initialSize.width, moved.frame.size.width, labels.intrinsicContentSize.width)
        labels.rootView = NativeLabels(ids: [1], events: events)
        print("removed", events.removed, labels.subviews.count, moved === labels.subviews.object(at: 0) as! NSTextField)
        labels.rootView = NativeLabels(ids: [], events: events)
        print("dismantled", events.removed, labels.subviews.count)
        let plain = NSHostingView(rootView: PlainView())
        let child = plain.subviews.object(at: 0) as! CountedView
        plain.rootView = PlainView()
        print("retained", child.removals, plain.intrinsicContentSize.width)
        let factory = ModelFactory()
        let owned = NSHostingView(rootView: OwnedRow(id: 1, factory: factory))
        func checkOwned(_ value: String) -> Bool {
            let label = owned.subviews.object(at: 0) as! NSTextField
            return label.stringValue.isEqual(to: value._bridgeToObjectiveC())
        }
        (owned.subviews.object(at: 1) as! NSButton).performClick(nil)
        owned.rootView = OwnedRow(id: 1, factory: factory, disabled: true)
        print("owned", checkOwned("1:false"), factory.created)
        owned.rootView = OwnedRow(id: 2, factory: factory)
        print("new identity", checkOwned("0:true"), factory.created)
        factory.model?.count = 79
        let changes = ChangeEvents()
        let observer = NSHostingView(rootView: ChangeRow(value: nil, events: changes).id(1))
        observer.rootView = ChangeRow(value: 2, events: changes).id(1)
        observer.rootView = ChangeRow(value: 2, events: changes).id(1)
        let preserved = observer.subviews.object(at: 0) as! NSTextField
        print("changes", changes.values, changes.current, changes.calls, preserved.stringValue.isEqual(to: "2"._bridgeToObjectiveC()))
        observer.rootView = ChangeRow(value: 2, events: changes).id(2)
        let reset = observer.subviews.object(at: 0) as! NSTextField
        print("changed identity", changes.values, changes.current, changes.calls, reset.stringValue.isEqual(to: "0"._bridgeToObjectiveC()))
        let model = CounterModel()
        let active = NSHostingView(rootView: Form(model: model))
        (active.subviews.object(at: 1) as! NSButton).performClick(nil)
        let updated = active.subviews.object(at: 0) as! NSTextField
        let inactive = active.subviews.object(at: 2) as! NSButton
        inactive.performClick(nil)
        print("model", updated.stringValue.isEqual(to: "Count 10"._bridgeToObjectiveC()), model.count, inactive.isEnabled)
        // No button action here. objectWillChange must refresh the view
        // after the property setter has installed the new value.
        model.count = 25
        Task { @MainActor in
            let label = active.subviews.object(at: 0) as! NSTextField
            print("observed", label.stringValue.isEqual(to: "Count 25"._bridgeToObjectiveC()))
            print("owned observed", checkOwned("79:true"), factory.created)
            let refreshed = observer.subviews.object(at: 0) as! NSTextField
            print("change refresh", refreshed.stringValue.isEqual(to: "1"._bridgeToObjectiveC()), changes.calls)
            print("done")
            exit(0)
        }
        #else
        print("done")
        exit(0)
        #endif
    }
}

#if ALCHEMY_SWIFTUI_HOSTING
final class CountedView: NSView {
    var removals = 0
    override func removeFromSuperview() {
        removals += 1
        super.removeFromSuperview()
    }
}

struct PlainView: NSViewRepresentable {
    func makeNSView(context: Context) -> CountedView {
        CountedView(frame: CGRect(origin: CGPoint(), size: CGSize(width: 42, height: 24)))
    }
    func updateNSView(_ view: CountedView, context: Context) {}
}

final class LabelEvents {
    var made = 0
    var removed: [Int] = []
}

struct NativeLabel: NSViewRepresentable {
    final class Coordinator {
        let label: NativeLabel
        var updates = 0
        init(_ label: NativeLabel) { self.label = label }
    }

    let id: Int
    let events: LabelEvents

    func makeCoordinator() -> Coordinator { Coordinator(self) }
    func makeNSView(context: Context) -> NSTextField {
        events.made += 1
        return NSTextField.label(with: ""._bridgeToObjectiveC())
    }
    func updateNSView(_ view: NSTextField, context: Context) {
        context.coordinator.updates += 1
        view.stringValue = "\(id):\(context.coordinator.updates):\(context.environment.isEnabled)"._bridgeToObjectiveC()
    }
    func sizeThatFits(_ proposal: ProposedViewSize, nsView: NSTextField, context: Context) -> CGSize? {
        CGSize(width: context.environment.isEnabled ? 72 : 98, height: 24)
    }
    static func dismantleNSView(_ view: NSTextField, coordinator: Coordinator) {
        coordinator.label.events.removed.append(coordinator.label.id)
    }
}

struct NativeLabels: View {
    let ids: [Int]
    let events: LabelEvents
    var disabled = false
    var body: some View {
        VStack {
            ForEach(ids, id: \.self) { id in NativeLabel(id: id, events: events).disabled(disabled) }
        }
    }
}

final class CounterModel: ObservableObject {
    @Published var count = 0
}

final class ModelFactory {
    var created = 0
    weak var model: CounterModel?
    func make() -> CounterModel {
        let value = CounterModel()
        created += 1
        model = value
        return value
    }
}

struct OwnedRow: View {
    let id: Int
    let factory: ModelFactory
    var disabled = false
    var body: some View {
        ForEach([id], id: \.self) { _ in OwnedCounter(factory: factory).disabled(disabled) }
    }
}

struct OwnedCounter: View {
    @StateObject private var model: CounterModel
    @Environment(\.isEnabled) private var enabled
    init(factory: ModelFactory) { _model = StateObject(wrappedValue: factory.make()) }
    var body: some View {
        VStack {
            Text("\(model.count):\(enabled)")
            Button("Increment") { $model.count.wrappedValue += 1 }
        }
    }
}

struct ModelLabel: View {
    @EnvironmentObject var model: CounterModel
    var body: some View { Text("Count \(model.count)") }
}

final class ChangeEvents {
    var values: [Int] = []
    var current: [Int] = []
    var calls = 0
}

struct ChangeRow: View {
    let value: Int?
    let events: ChangeEvents
    @State private var count = 0
    init(value: Int?, events: ChangeEvents) {
        self.value = value
        self.events = events
    }
    var body: some View {
        Text("\(count)")
            .onChange(of: value, initial: true) { previous, current in
                events.values.append(previous ?? -1)
                events.values.append(current ?? -1)
                count += 1
            }
            .onChange(of: value, perform: { events.current.append($0 ?? -1) })
            .onChange(of: value) { events.calls += 1 }
    }
}

struct Form: View {
    @ObservedObject var model: CounterModel
    var body: some View {
        VStack {
            ModelLabel().environmentObject(model)
            Button("Add ten") { model.count += 10 }
            Button("Disabled") { model.count += 100 }.disabled(true)
        }
    }
}

struct Counter: View {
    @State var count = 0
    @State var checked = false
    var body: some View {
        VStack(alignment: .leading, spacing: 5) {
            Text("Count \(count)").frame(width: 140, height: 30)
            HStack(spacing: 10) {
                Button("Increment") { count += 1 }.frame(width: 100, height: 36)
                Toggle("Flag", isOn: $checked).frame(width: 70, height: 36)
            }
        }.padding(4)
    }
}
#endif

// Settings is a separate, unopened scene.
struct FixtureView: View {
    var body: Never { fatalError("not rendered") }
}

#if ALCHEMY_SWIFTUI_HOSTING
typealias FixtureAppProtocol = AlchemySourceApp
#else
typealias FixtureAppProtocol = App
#endif

@main
struct FixtureApp: FixtureAppProtocol {
    @NSApplicationDelegateAdaptor(FixtureDelegate.self) var delegate

    var body: some Scene {
        Settings { FixtureView() }
    }
}
