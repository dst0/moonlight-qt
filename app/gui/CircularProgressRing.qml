import QtQuick 2.9

Canvas {
    id: ring

    property real progress: 0
    property color trackColor: "#3b424d"
    property color fillColor: "#3fb950"
    property real strokeWidth: 2.5

    implicitWidth: 18
    implicitHeight: 18
    antialiasing: true

    onProgressChanged: requestPaint()
    onTrackColorChanged: requestPaint()
    onFillColorChanged: requestPaint()
    onStrokeWidthChanged: requestPaint()
    onWidthChanged: requestPaint()
    onHeightChanged: requestPaint()
    onVisibleChanged: if (visible) requestPaint()
    Component.onCompleted: requestPaint()

    onPaint: {
        var ctx = getContext("2d")
        if (!ctx) {
            return
        }
        ctx.reset()
        ctx.clearRect(0, 0, width, height)

        var p = Math.max(0, Math.min(100, progress))
        var cx = width / 2
        var cy = height / 2
        var r = Math.max(1, Math.min(width, height) / 2 - strokeWidth / 2)

        ctx.beginPath()
        ctx.arc(cx, cy, r, 0, Math.PI * 2, false)
        ctx.strokeStyle = trackColor
        ctx.lineWidth = strokeWidth
        ctx.stroke()

        if (p > 0) {
            var startAngle = -Math.PI / 2
            var endAngle = p >= 100
                           ? (startAngle + Math.PI * 2)
                           : (startAngle + (Math.PI * 2) * (p / 100.0))
            ctx.beginPath()
            ctx.arc(cx, cy, r, startAngle, endAngle, false)
            ctx.strokeStyle = fillColor
            ctx.lineWidth = strokeWidth
            ctx.lineCap = (p >= 100 ? "butt" : "round")
            ctx.stroke()
        }
    }
}
