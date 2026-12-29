// DashboardRenderer.qml
//
// Renders a dashboard spec (JS object, typically parsed from JSON) into a
// live grid of widget instances. This is the Phase 2 hinge that lets
// dashboards live as data files instead of hand-written QML.
//
// Uses manual absolute positioning rather than GridLayout. GridLayout's
// fillHeight + rowSpan interaction doesn't give proportional sizing (a
// cell with rowSpan=4 ends up the same height as a rowSpan=1 peer), and
// we want deterministic grid cells anyway — that's the snap-to-grid model
// the eventual editor (Phase 3) will work against.
//
// Spec format (schema 1; schema 2 adds the optional "layouts" below):
// {
//   "id":          "sport",
//   "label":       "Sport",
//   "schema":      1,
//   "gridColumns": 12,
//   "gridRows":    8,
//   "margins":     20,        // optional dp — outer padding around grid (default 20)
//   "spacing":     16,        // optional dp — gap between cells (default 16)
//   "cells": [
//     {
//       "type":     "CircularGauge",
//       "paramId":  "RPM",
//       "col":      6,  "row":     0,
//       "colSpan":  6,  "rowSpan": 4,
//       "props":    { "showNeedle": true, "redlineStart": 6500 }
//     },
//     ...
//   ],
//   "layouts": {             // schema 2, optional: where each cell goes on
//     "portrait": {          // a portrait screen, one placement per cell
//       "gridColumns": 8, "gridRows": 12,
//       "cells": [ { "col": 0, "row": 0, "colSpan": 8, "rowSpan": 5 }, ... ]
//     }
//   }
// }
//
// Portrait: when the renderer is taller than wide it lays the cells out by
// dashboardManager.orientedSpec(spec, true): layouts.portrait, or, for a
// spec without one, a layout derived from the landscape one by fixed rules
// (DashboardGrid::derivePortrait), the same every time. Data and options
// are the cells' own either way.
//
// Unknown cell `type` values render as nothing (logged). Cells without a
// `paramId` are still placed — some widgets (WarningLight driven by
// explicit `value`) can be used decoratively.
//
// Newer schema: a spec whose `schema` is above what this build reads
// (dashboardManager.supportedSchema; 2 without a manager) renders no cells,
// polls nothing, and shows one "needs a newer OCTAVE" message. Import
// already refuses such files; this covers one copied into the folder by hand.
//
// Alert banner: unless the spec says "alertBanner": false, every widget
// whose value is at its critical limit (critAbove / critBelow, the gauges'
// own red level) is named with its value in a red strip along the top, so a
// small gauge in a corner can't go red unnoticed. Warnings (amber) stay on
// the gauge. `activeAlerts` is the same list for a host.
//
// Vehicle gate: once a connected vehicle has been scanned
// (OBDParameterModel.vehicleKnown), a cell bound to a PID that vehicle
// doesn't report shows a "not supported" placeholder instead of a gauge
// that would sit at zero forever.

import QtQuick 2.15
import ".." as App
import "../gauges/AlertLevel.js" as AlertLevel
import "CellProps.js" as CellProps

Item {
    id: root

    // The dashboard spec to render. Typically a JS object parsed from JSON
    // by DashboardManager; can also be an inline object literal for testing.
    property var spec: null

    readonly property int supportedSchema:
        (typeof dashboardManager !== "undefined" && dashboardManager) ? dashboardManager.supportedSchema : 2
    readonly property bool tooNew: !!spec && spec.schema !== undefined && Number(spec.schema) > supportedSchema

    // Taller than wide: the portrait layout. `_laid` is the spec as laid
    // out on this shape (positions and grid only; everything else is spec's)
    readonly property bool portrait: height > width
    readonly property var _laid: (spec && portrait && !tooNew && typeof dashboardManager !== "undefined"
                                  && dashboardManager) ? dashboardManager.orientedSpec(spec, true) : spec

    // Every distinct paramId the spec binds — the host registers these with
    // obdManager.setParameterDemand() so exactly these PIDs get polled. A
    // self-binding type's own readings (the catalog's `demand`: the shift
    // light's RPM) are in it too.
    readonly property var paramIds: {
        var seen = {}, out = []
        var cells = (spec && spec.cells && !tooNew) ? spec.cells : []
        for (var i = 0; i < cells.length; i++) {
            var id = cells[i].paramId
            if (id && !seen[id]) { seen[id] = true; out.push(id) }
            var m = App.WidgetCatalog.metaFor(cells[i].type)
            var extra = (m && m.demand) ? m.demand : []
            for (var d = 0; d < extra.length; d++)
                if (!seen[extra[d]]) { seen[extra[d]] = true; out.push(extra[d]) }
        }
        return out
    }

    // True when the spec shows the motion sensor: a widget type the catalog
    // marks `usesImu` (G-Force, Compass) or a cell bound to an IMU reading.
    // The host asks for the full IMU rate from it (App.ImuDemand).
    readonly property bool usesImu: {
        var cells = (spec && spec.cells && !tooNew) ? spec.cells : []
        for (var i = 0; i < cells.length; i++) {
            var m = App.WidgetCatalog.metaFor(cells[i].type)
            if (m && m.usesImu === true) return true
            if (cells[i].paramId && App.OBDParameterModel.isSensorParameter(cells[i].paramId)) return true
        }
        return false
    }

    // ── Taps (off by default: a dashboard is display only) ──
    // With `interactive`, a tap on a cell emits cellTapped(action, index):
    // the cell's `props.tapAction`, else its type's `defaultTapAction` from
    // the catalog ("media", "obd", "sensors", "vehicle"; a PID-bound cell
    // without one is "obd", or "sensors" for an IMU reading), never for
    // "none". What an action opens is the host's business (Home maps them to
    // pages). A widget keeps a
    // tap to itself (its own buttons, a slider) by having
    // `function octaveConsumesTap(x, y)` return true for that spot.
    property bool interactive: false
    signal cellTapped(string action, int index)

    function tapActionFor(cellSpec) {
        if (!cellSpec) return "none"
        var own = cellSpec.props ? cellSpec.props.tapAction : undefined
        if (typeof own === "string" && own !== "") return own
        var m = App.WidgetCatalog.metaFor(cellSpec.type)
        if (m && typeof m.defaultTapAction === "string" && m.defaultTapAction !== "") return m.defaultTapAction
        if (cellSpec.paramId)
            return App.OBDParameterModel.isSensorParameter(cellSpec.paramId) ? "sensors" : "obd"
        return "none"
    }

    // Where cell `index` is drawn, in this item's coordinates
    function cellRect(index) {
        var cells = (_laid && _laid.cells) ? _laid.cells : []
        if (index < 0 || index >= cells.length) return Qt.rect(0, 0, 0, 0)
        var c = cells[index]
        var cs = c.colSpan !== undefined ? c.colSpan : 1, rs = c.rowSpan !== undefined ? c.rowSpan : 1
        return Qt.rect(_margin + (c.col || 0) * (_cellW + _spacing), _margin + (c.row || 0) * (_cellH + _spacing),
                       cs * _cellW + (cs - 1) * _spacing, rs * _cellH + (rs - 1) * _spacing)
    }

    // Widget registry: type-string → absolute QML source URL. Owned by the
    // App.WidgetCatalog singleton so the renderer, the editor palette, and the
    // editor properties panel all agree on the supported primitive set without
    // drift (see frontend/dashboards/WidgetCatalog.qml).
    function sourceForType(typeName) {
        return App.WidgetCatalog.urlFor(typeName)
    }

    // Grid geometry (derived from spec, with sensible defaults).
    // `margins` = outer padding around the whole grid.
    // `spacing` = gap between adjacent cells. Kept separate so callers can
    // have tight cells inside a roomy outer frame, or vice versa.
    readonly property int _cols: (_laid && _laid.gridColumns) ? _laid.gridColumns : 12
    readonly property int _rows: (_laid && _laid.gridRows)    ? _laid.gridRows    : 6
    readonly property real _margin:
        (spec && spec.margins !== undefined) ? App.Spacing.dp(spec.margins)
                                             : App.Spacing.dp(20)
    readonly property real _spacing:
        (spec && spec.spacing !== undefined) ? App.Spacing.dp(spec.spacing)
                                             : App.Spacing.dp(16)

    // Cell size = remaining space after margins & gutters, divided by the
    // row/column count. Clamped to >=1 so widgets never go negative-width
    // while the parent is laying out.
    readonly property real _cellW: Math.max(1,
        (width  - 2 * _margin - _spacing * (_cols - 1)) / _cols)
    readonly property real _cellH: Math.max(1,
        (height - 2 * _margin - _spacing * (_rows - 1)) / _rows)

    function _limit(v) {
        var n = (v === undefined || v === null || v === "" || v === "NaN") ? NaN : Number(v)
        return isFinite(n) ? n : NaN
    }

    // The cells with a critical limit (from the spec alone)
    readonly property var _alertCells: {
        var out = []
        var cells = (spec && spec.cells && !tooNew && spec.alertBanner !== false) ? spec.cells : []
        for (var i = 0; i < cells.length; i++) {
            var c = cells[i], p = c.props || {}
            if (!c.paramId) continue
            var above = _limit(p.critAbove), below = _limit(p.critBelow)
            if (!isFinite(above) && !isFinite(below)) continue
            out.push({ "paramId": c.paramId, "critAbove": above, "critBelow": below, "title": p.title || "",
                       "min": _limit(p.min), "max": _limit(p.max),
                       "hold": _limit(p.alertHysteresis) })
        }
        return out
    }
    // paramId -> the level its banner showed last, for the same hold the
    // gauges use (AlertLevel.levelHeld). A plain object written inside the
    // activeAlerts binding: no notification, so no loop. Without it a
    // reading hovering at its critical limit popped the banner in and out
    // on every sample.
    property var _alertMemo: ({})
    on_AlertCellsChanged: _alertMemo = ({})

    // [{paramId, text}] of the cells at their critical level now, one per PID
    // (off screen the list stays as it was, and is worked out again on return)
    property var _alertsShown: ({ "list": [] })
    readonly property var activeAlerts: {
        if (!visible) return _alertsShown.list
        var out = [], seen = {}
        for (var i = 0; i < _alertCells.length; i++) {
            var a = _alertCells[i]
            if (seen[a.paramId]) continue
            var raw = App.OBDParameterModel.rawValue(a.paramId)
            var memo = _alertMemo[a.paramId] || (_alertMemo[a.paramId] = { "level": 0, "key": "" })
            if (typeof raw !== "number") { memo.level = 0; continue }
            // Exactly what the cell's gauge does (ValueGaugeBase): the spec's
            // limits, range and hold are in the PID's own unit and reach the
            // gauge in the display unit (CellProps), where it compares, so
            // the strip and the gauge enter and leave critical together
            var m = App.OBDParameterModel
            var shownInfo = m.displayInfo(a.paramId)
            var v = m.toDisplay(a.paramId, raw)
            var hold = AlertLevel.margin(isFinite(a.min) ? m.toDisplay(a.paramId, a.min) : (shownInfo ? shownInfo.min : NaN),
                                         isFinite(a.max) ? m.toDisplay(a.paramId, a.max) : (shownInfo ? shownInfo.max : NaN),
                                         m.decimalsFor(a.paramId),
                                         m.toDisplayDelta(a.paramId, a.hold))
            if (AlertLevel.track(memo, v, NaN, NaN, m.toDisplay(a.paramId, a.critAbove),
                                 m.toDisplay(a.paramId, a.critBelow), hold) !== 2) continue
            seen[a.paramId] = true
            var info = App.OBDParameterModel.getParamInfo(a.paramId)
            out.push({ "paramId": a.paramId,
                       "text": (a.title || info.title) + " " + Number(v).toFixed(App.OBDParameterModel.decimalsFor(a.paramId))
                               + (info.unit ? " " + info.unit : "") })
        }
        _alertsShown.list = out
        return out
    }

    Rectangle {
        objectName: "dashAlertBanner"
        visible: root.activeAlerts.length > 0
        z: 50
        anchors.top: parent.top
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.topMargin: Math.max(2, root._margin / 4)
        width: Math.min(parent.width - App.Spacing.dp(16), alertText.implicitWidth + App.Spacing.dp(28))
        height: alertText.implicitHeight + App.Spacing.dp(10)
        radius: height / 2
        color: App.Style.statusDanger
        SequentialAnimation on opacity {
            // Not while the dashboard is off screen (another page, swiped away)
            running: root.activeAlerts.length > 0 && root.visible
            loops: Animation.Infinite
            NumberAnimation { to: 0.7; duration: 600; easing.type: Easing.InOutQuad }
            NumberAnimation { to: 1.0; duration: 600; easing.type: Easing.InOutQuad }
        }
        Text {
            id: alertText
            anchors.centerIn: parent
            width: Math.min(implicitWidth, parent.parent.width - App.Spacing.dp(40))
            elide: Text.ElideRight
            text: root.activeAlerts.map(function(a) { return a.text }).join("   \u00B7   ")
            color: "white"
            font.family: App.Style.fontFamily
            font.bold: true
            font.pixelSize: App.Spacing.overallText * 0.95
        }
    }

    Text {
        objectName: "dashTooNew"
        visible: root.tooNew
        anchors.centerIn: parent
        width: parent.width - App.Spacing.dp(40)
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.WordWrap
        text: "This dashboard needs a newer version of OCTAVE"
              + (root.spec && root.spec.label ? " (\u201C" + root.spec.label + "\u201D)" : "")
              + ". Update OCTAVE to show it."
        color: App.Style.obdLabelColor
        font.family: App.Style.fontFamily
        font.pixelSize: App.Spacing.overallText
    }

    Repeater {
        model: (root._laid && root._laid.cells && !root.tooNew) ? root._laid.cells : []
        delegate: Item {
            id: cell

            readonly property int _col:     modelData.col     !== undefined ? modelData.col     : 0
            readonly property int _row:     modelData.row     !== undefined ? modelData.row     : 0
            readonly property int _colSpan: modelData.colSpan !== undefined ? modelData.colSpan : 1
            readonly property int _rowSpan: modelData.rowSpan !== undefined ? modelData.rowSpan : 1

            x: root._margin + _col * (root._cellW + root._spacing)
            y: root._margin + _row * (root._cellH + root._spacing)
            width:  _colSpan * root._cellW + (_colSpan - 1) * root._spacing
            height: _rowSpan * root._cellH + (_rowSpan - 1) * root._spacing
            // Hard backstop: a widget's content may never paint outside its
            // cell, however small the user sizes it.
            clip: true

            // Spec validation: an unknown `type` (typo, or a widget removed
            // from WidgetCatalog) is logged and skipped; an unknown `paramId`
            // is logged and left unbound so the widget shows its placeholder
            // instead of binding to nothing.
            readonly property bool _knownType: App.WidgetCatalog.isKnownType(modelData.type)
            readonly property bool _knownParam:
                modelData.paramId === undefined || modelData.paramId === ""
                || App.OBDParameterModel.hasParameter(modelData.paramId)
            Component.onCompleted: {
                if (!_knownType)
                    console.warn("DashboardRenderer: unknown widget type \"" + modelData.type
                                 + "\" in dashboard \"" + (root.spec && root.spec.id ? root.spec.id : "?")
                                 + "\" — cell skipped")
                else if (!_knownParam)
                    console.warn("DashboardRenderer: unknown paramId \"" + modelData.paramId
                                 + "\" for " + modelData.type + " in dashboard \""
                                 + (root.spec && root.spec.id ? root.spec.id : "?") + "\" — left unbound")
            }

            readonly property bool _unsupported:
                _knownParam && modelData.paramId !== undefined && modelData.paramId !== ""
                && App.OBDParameterModel.vehicleKnown
                && !App.OBDParameterModel.isSupported(modelData.paramId)

            // `props.frame`: the cell as a card, whatever the widget
            // (dashboards/CellFrame.qml; the editor canvas draws the same)
            readonly property bool _framed: !!modelData.props && modelData.props.frame === true
            CellFrame { id: cellFrame; visible: cell._framed; anchors.fill: parent }

            Loader {
                id: widgetLoader
                anchors.fill: parent
                anchors.margins: cell._framed ? cellFrame.inset(cell.width, cell.height) : 0
                asynchronous: true
                // A cell the vehicle does not report shows the placeholder
                // below and loads no widget behind it
                active: cell._knownType && !cell._unsupported
                source: cell._knownType ? root.sourceForType(modelData.type) : ""

                onLoaded: {
                    if (!item) {
                        console.warn("DashboardRenderer: widget failed to load:", modelData.type)
                        return
                    }

                    // Force the loaded Item to fill the Loader. Loader's
                    // built-in auto-sizing is unreliable when the loaded
                    // root Item has no implicit size and no internal
                    // anchors.fill — the widget ends up partial-size.
                    item.width  = Qt.binding(function() { return widgetLoader.width  })
                    item.height = Qt.binding(function() { return widgetLoader.height })

                    // Bind PID first so widget metadata (title/unit/min/max)
                    // auto-populates before any explicit prop overrides.
                    // Skipped for empty ids and for self-binding widgets
                    // that have no paramId property (Now Playing, G-Force…).
                    if (modelData.paramId !== undefined && modelData.paramId !== ""
                            && item.paramId !== undefined && cell._knownParam) {
                        item.paramId = modelData.paramId
                    }

                    // The cell's props: only the ones the catalog names for
                    // this type, each on its own (dashboards/CellProps.js)
                    CellProps.apply(item, modelData.type, modelData.paramId || "", modelData.props || {},
                                    App.WidgetCatalog, App.OBDParameterModel, "DashboardRenderer")
                }

                onStatusChanged: {
                    if (status === Loader.Error) {
                        console.warn("DashboardRenderer: load error for type",
                                     modelData.type, "source:", source)
                    }
                }
            }

            // Passive: a widget's own buttons and sliders still get the touch
            TapHandler {
                enabled: root.interactive
                onTapped: function(eventPoint) {
                    var w = widgetLoader.item
                    if (w && typeof w.octaveConsumesTap === "function"
                            && w.octaveConsumesTap(eventPoint.position.x, eventPoint.position.y))
                        return
                    var action = root.tapActionFor(modelData)
                    if (action !== "none")
                        root.cellTapped(action, index)
                }
            }

            // "Not supported by this vehicle" placeholder (see header).
            Rectangle {
                objectName: "dashUnsupported_" + index
                visible: cell._unsupported
                anchors.fill: parent
                radius: App.Spacing.dp(8)
                color: Qt.darker(App.Style.obdBoxBackground, 1.08)
                border.color: Qt.darker(App.Style.obdBarColor, 1.8)
                border.width: 1
                opacity: 0.8

                Column {
                    anchors.centerIn: parent
                    width: parent.width - App.Spacing.dp(12)
                    spacing: App.Spacing.dp(2)
                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                        // Self-binding cells (media widgets) have no paramId
                        text: (modelData.props && modelData.props.title)
                              ? modelData.props.title
                              : (modelData.paramId ? App.OBDParameterModel.getParamInfo(modelData.paramId).title : "")
                        color: App.Style.obdLabelColor
                        font.family: App.Style.fontFamily
                        font.pixelSize: Math.max(9, Math.min(App.Spacing.overallText, cell.height * 0.18))
                        font.bold: true
                    }
                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        text: "Not supported by this vehicle"
                        color: App.Style.obdLabelColor
                        opacity: 0.75
                        font.family: App.Style.fontFamily
                        font.pixelSize: Math.max(8, Math.min(App.Spacing.overallText * 0.75, cell.height * 0.13))
                    }
                }
            }
        }
    }
}
