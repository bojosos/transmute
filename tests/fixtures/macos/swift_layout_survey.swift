// Verify the survey against compiler-generated guest metadata without
// constructing a SwiftUI app or invoking its copy/destroy witnesses.
import SwiftUI

struct Matching { var value: Binding<Int> }
@_alignment(16) struct Aligned { var value: Binding<Int> }
struct Multiple { var value: Binding<Int>; var flag: Bool }
struct Nested { var value: FocusState<Bool>.Binding }

@main struct LayoutSurveyFixture {
    static func main() {
        // Keep the four metadata records even in an optimized guest.
        let wrappers: [Any.Type] = [Matching.self, Aligned.self, Multiple.self, Nested.self]
        var records: [String] = []
        _LayoutSurvey.verify { records.append($0) }
        func check(_ kind: String, _ index: Int) -> Bool {
            let prefix = kind + " " + _typeName(wrappers[index], qualified: true) + ".value "
            return records.filter { $0.hasPrefix(prefix) }.count == 1
        }
        guard check("consistent", 0), check("divergent", 1), check("inconclusive", 2),
              records.last == "verify done: 1 consistent, 1 divergent, 1 inconclusive" else {
            for record in records { print(record) }
            fatalError("unexpected SwiftUI layout assessment")
        }
        print("SwiftUI layout survey passed")
    }
}
