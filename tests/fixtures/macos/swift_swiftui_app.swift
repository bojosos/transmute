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
final class CounterModel: ObservableObject {
    @Published var count = 0
}

struct ModelLabel: View {
    @EnvironmentObject var model: CounterModel
    var body: some View { Text("Count \(model.count)") }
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
