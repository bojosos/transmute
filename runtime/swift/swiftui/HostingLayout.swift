// Hosting uses AppKit points and the native, bottom-up NSView coordinate
// system. Measure once, then place the same views again on a resize.
internal struct _HostedLayout {
    let size: CGSize
    let views: [NSView]
    let flexible: Axis.Set
    let place: (CGRect) -> Void

    init(_ size: CGSize, views: [NSView], flexible: Axis.Set = [], place: @escaping (CGRect) -> Void) {
        self.size = size
        self.views = views
        self.flexible = flexible
        self.place = place
    }

    init(_ view: NSView) {
        self.init(view.frame.size, views: [view]) { view.frame = $0 }
    }

    func aligned(in bounds: CGRect, _ alignment: Alignment = .center) {
        var rect = CGRect(origin: bounds.origin, size: size)
        if flexible.contains(.horizontal) { rect.size.width = bounds.size.width }
        if flexible.contains(.vertical) { rect.size.height = bounds.size.height }
        let dx = bounds.size.width - rect.size.width
        let dy = bounds.size.height - rect.size.height
        rect.origin.x += alignment.horizontal == .leading ? 0 : alignment.horizontal == .trailing ? dx : dx / 2
        rect.origin.y += alignment.vertical == .bottom ? 0 : alignment.vertical == .top ? dy : dy / 2
        place(rect)
    }

    func padded(_ edges: Edge.Set, _ amount: EdgeInsets) -> Self {
        let left = edges.contains(.leading) ? amount.leading : 0
        let bottom = edges.contains(.bottom) ? amount.bottom : 0
        let dx = left + (edges.contains(.trailing) ? amount.trailing : 0)
        let dy = bottom + (edges.contains(.top) ? amount.top : 0)
        return Self(CGSize(width: max(0, size.width + dx), height: max(0, size.height + dy)),
                    views: views, flexible: flexible) { rect in
            place(CGRect(origin: CGPoint(x: rect.origin.x + left, y: rect.origin.y + bottom),
                         size: CGSize(width: max(0, rect.size.width - dx), height: max(0, rect.size.height - dy))))
        }
    }

    func framed(_ frame: _FrameLayout) -> Self {
        var flex = flexible
        if frame.width != nil { flex.remove(.horizontal) }
        if frame.height != nil { flex.remove(.vertical) }
        return Self(CGSize(width: frame.width ?? size.width, height: frame.height ?? size.height),
                    views: views, flexible: flex) { aligned(in: $0, frame.alignment) }
    }

    func flexibleFrame(_ frame: _FlexFrameLayout) -> Self {
        func fit(_ value: CGFloat, _ lower: CGFloat?, _ upper: CGFloat?) -> CGFloat {
            max(lower ?? 0, min(value, upper ?? .infinity))
        }
        var flex = flexible
        if frame.maxWidth == .infinity { flex.insert(.horizontal) }
        if frame.maxHeight == .infinity { flex.insert(.vertical) }
        let ideal = CGSize(width: fit(frame.idealWidth ?? size.width, frame.minWidth, frame.maxWidth),
                           height: fit(frame.idealHeight ?? size.height, frame.minHeight, frame.maxHeight))
        return Self(ideal, views: views, flexible: flex) { rect in
            var limited = rect
            limited.size.width = fit(rect.size.width, frame.minWidth, frame.maxWidth)
            limited.size.height = fit(rect.size.height, frame.minHeight, frame.maxHeight)
            aligned(in: limited, frame.alignment)
        }
    }

    func fixedSize(_ frame: _FixedSizeLayout) -> Self {
        var flex = flexible
        if frame.horizontal { flex.remove(.horizontal) }
        if frame.vertical { flex.remove(.vertical) }
        return Self(size, views: views, flexible: flex, place: place)
    }

    func offset(_ offset: CGSize) -> Self {
        Self(size, views: views, flexible: flexible) { rect in
            var translated = rect
            translated.origin.x += offset.width
            translated.origin.y -= offset.height
            place(translated)
        }
    }

    enum Direction { case right, down, overlay }

    static func stack(_ children: [Self], _ direction: Direction = .overlay,
                      alignment: Alignment = .center, spacing: CGFloat = 0) -> Self {
        let main: Axis.Set = direction == .right ? .horizontal : .vertical
        var size = CGSize()
        var flex: Axis.Set = []
        var flexibleCount = 0
        for item in children {
            size.width = direction == .right ? size.width + item.size.width : max(size.width, item.size.width)
            size.height = direction == .down ? size.height + item.size.height : max(size.height, item.size.height)
            flex.formUnion(item.flexible)
            if item.flexible.contains(main) { flexibleCount += 1 }
        }
        let gaps = CGFloat(max(0, children.count - 1)) * spacing
        if direction == .right { size.width += gaps }
        if direction == .down { size.height += gaps }
        return Self(size, views: children.flatMap { $0.views }, flexible: flex) { bounds in
            let extra = direction == .right ? bounds.size.width - size.width : bounds.size.height - size.height
            let share = flexibleCount == 0 ? 0 : max(0, extra) / CGFloat(flexibleCount)
            var x = bounds.origin.x
            var top = bounds.origin.y + bounds.size.height
            for item in children {
                var cell = bounds
                let stretch = item.flexible.contains(main) ? share : 0
                if direction == .right {
                    cell.origin.x = x
                    cell.size.width = item.size.width + stretch
                    x += cell.size.width + spacing
                } else if direction == .down {
                    cell.size.height = item.size.height + stretch
                    cell.origin.y = top - cell.size.height
                    top = cell.origin.y - spacing
                }
                item.aligned(in: cell, alignment)
            }
        }
    }
}
