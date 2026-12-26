import QtQuick 2.9
import QtQuick.Controls 2.5
import QtQuick.Controls.Material 2.2
import QtQuick.Layouts 1.3

import UpdateManager 1.0

NavigableDialog {
    id: dialog

    readonly property bool isDarkTheme: (typeof window !== "undefined" && window.theme && window.theme.isDark) ? true : false
    readonly property color bgCard: isDarkTheme ? "#252932" : "#f6f8fa"
    readonly property color bgLog: isDarkTheme ? "#1a1d24" : "#f6f8fa"
    readonly property color borderColor: isDarkTheme ? "#343b46" : "#d0d7de"
    readonly property color textPrimary: isDarkTheme ? "#f0f6fc" : "#1f2328"
    readonly property color textMuted: isDarkTheme ? "#9ea7b3" : "#59636e"
    readonly property color successColor: isDarkTheme ? "#3fb950" : "#1a7f37"
    readonly property color accentColor: isDarkTheme ? "#58a6ff" : "#0969da"
    readonly property color dangerColor: isDarkTheme ? "#f85149" : "#cf222e"
    readonly property color warnColor: isDarkTheme ? "#d29922" : "#9a6700"
    readonly property color progressTrackColor: isDarkTheme ? "#3b424d" : "#d0d7de"

    readonly property int overlayAvailW: (Overlay.overlay && Overlay.overlay.width > 0)
                                         ? Overlay.overlay.width
                                         : (parent && parent.width > 0 ? parent.width : 1280)
    readonly property int overlayAvailH: (Overlay.overlay && Overlay.overlay.height > 0)
                                         ? Overlay.overlay.height
                                         : (parent && parent.height > 0 ? parent.height : 720)

    readonly property bool isMacOs: Qt.platform.os === "osx"
    property bool showLogs: false
    property bool extraActiveStream: false
    property string editingHostKey: ""
    property string editingSshDraft: ""

    function monospaceFontFamily() {
        if (Qt.platform.os === "osx" || Qt.platform.os === "macos") return "Menlo"
        if (Qt.platform.os === "windows") return "Consolas"
        return "monospace"
    }
    readonly property string monoFontFamily: monospaceFontFamily()

    function handleUpdatingChanged() {
        if (UpdateManager.updating) {
            dialog.editingHostKey = ""
            dialog.editingSshDraft = ""
        }
    }

    function handleSaveHostCompleted(ok, hostKey) {
        if (ok && (dialog.editingHostKey === hostKey || hostKey.length === 0)) {
            dialog.editingHostKey = ""
            dialog.editingSshDraft = ""
        }
    }

    Component.onCompleted: {
        UpdateManager.updatingChanged.connect(dialog.handleUpdatingChanged)
        UpdateManager.saveHostCompleted.connect(dialog.handleSaveHostCompleted)
        UpdateManager.logLinesChanged.connect(logContainer.syncLogText)
        if (dialog.showLogs) {
            logContainer.syncLogText()
        }
    }
    Component.onDestruction: {
        UpdateManager.updatingChanged.disconnect(dialog.handleUpdatingChanged)
        UpdateManager.saveHostCompleted.disconnect(dialog.handleSaveHostCompleted)
        UpdateManager.logLinesChanged.disconnect(logContainer.syncLogText)
    }

    function isNonLinuxHost(hostObj) {
        var os = (hostObj && hostObj.hostOs ? hostObj.hostOs : "").toLowerCase()
        return os === "windows" || os === "macos"
    }

    function isOfflineHost(hostObj) {
        return !!(hostObj && !hostObj.online && !hostObj.reachable)
    }

    function selectedHostKeysList() {
        var keys = []
        var list = UpdateManager.hosts
        for (var i = 0; i < list.length; ++i) {
            var h = list[i]
            if (!dialog.isNonLinuxHost(h) && !dialog.isOfflineHost(h) && h.selected !== false) {
                if (h.uuid && h.uuid.length > 0) {
                    keys.push(h.uuid)
                } else if (h.hostIp && h.hostIp.length > 0) {
                    keys.push(h.hostIp)
                } else if (h.name) {
                    keys.push(h.name)
                }
            }
        }
        return keys
    }

    function selectedTargetsHaveUpdate() {
        var list = UpdateManager.hosts
        for (var i = 0; i < list.length; ++i) {
            var h = list[i]
            if (!dialog.isNonLinuxHost(h) && !dialog.isOfflineHost(h) && h.selected !== false && h.updateAvailable === true) {
                return true
            }
        }
        if (dialog.isMacOs && includeClientBox.checked &&
                UpdateManager.clientStatus && UpdateManager.clientStatus.updateAvailable === true) {
            return true
        }
        return false
    }

    function primaryKeyForHost(hostObj) {
        if (hostObj.uuid && hostObj.uuid.length > 0) return hostObj.uuid
        if (hostObj.hostIp && hostObj.hostIp.length > 0) return hostObj.hostIp
        return hostObj.name || ""
    }

    function formatVersionWithCommit(version, commitShort, fallbackText) {
        var v = (version || "").trim()
        var c = (commitShort || "").trim().toLowerCase()
        if (c.length > 8) c = c.slice(0, 8)
        if (v.length > 0 && c.length > 0) return v + " (" + c + ")"
        if (v.length > 0) return v
        if (c.length > 0) return c
        return fallbackText
    }

    function progressRingFillColor(status) {
        if (status === "failed" || status === "rolled_back" || status === "error") return dialog.dangerColor
        if (status === "cancelled" || status === "cancelling" || status === "skipped") return dialog.warnColor
        return dialog.successColor
    }

    function deployStatusColor(status) {
        if (status === "updated" || status === "up_to_date" || status === "ok") return dialog.successColor
        if (status === "failed" || status === "rolled_back" || status === "error") return dialog.dangerColor
        if (status === "pending" || status === "queued" || status === "warn" || status === "cancelled" || status === "cancelling" || status === "skipped") return dialog.warnColor
        return dialog.accentColor
    }

    function deployStatusBg(status) {
        if (status === "updated" || status === "up_to_date" || status === "ok") {
            return isDarkTheme ? "#192d22" : "#dafbe1"
        }
        if (status === "failed" || status === "rolled_back" || status === "error") {
            return isDarkTheme ? "#351b1e" : "#ffebe9"
        }
        if (status === "pending" || status === "queued" || status === "warn" || status === "cancelled" || status === "cancelling" || status === "skipped") {
            return isDarkTheme ? "#2d2515" : "#fff8c5"
        }
        return isDarkTheme ? "#1b2c44" : "#ddf4ff"
    }

    function deployStatusBorder(status) {
        if (status === "updated" || status === "up_to_date" || status === "ok") {
            return isDarkTheme ? "#2ea043" : "#82cf97"
        }
        if (status === "failed" || status === "rolled_back" || status === "error") {
            return isDarkTheme ? "#8e2d2d" : "#ff8182"
        }
        if (status === "pending" || status === "queued" || status === "warn" || status === "cancelled" || status === "cancelling" || status === "skipped") {
            return isDarkTheme ? "#6e5117" : "#d4a72c"
        }
        return isDarkTheme ? "#2f5785" : "#80ccff"
    }

    width: Math.min(820, Math.min(overlayAvailW, Math.max(360, overlayAvailW - 40)))
    height: Math.min(760, Math.min(overlayAvailH, Math.max(320, overlayAvailH - 24)))
    leftPadding: 18
    rightPadding: 18
    topPadding: 6
    bottomPadding: 8
    background: Rectangle {
        radius: 8
        color: dialog.isDarkTheme ? "#22252c" : "#ffffff"
        border.width: 1
        border.color: dialog.borderColor
    }
    closePolicy: UpdateManager.updating ? Popup.NoAutoClose : (Popup.CloseOnEscape | Popup.CloseOnPressOutside)

    onOpened: {
        if (!UpdateManager.updating && !UpdateManager.checking) {
            UpdateManager.checkForUpdates()
        }
        Qt.callLater(function() {
            if (!dialog || !dialog.opened) {
                return
            }
            if (updateAllBtn.enabled) {
                updateAllBtn.forceActiveFocus(Qt.TabFocus)
            } else if (cancelOrCloseBtn.enabled) {
                cancelOrCloseBtn.forceActiveFocus(Qt.TabFocus)
            }
        })
    }

    onClosed: {
        dialog.editingHostKey = ""
        dialog.editingSshDraft = ""
    }

    onShowLogsChanged: {
        if (showLogs) {
            logContainer.autoScrollLogs = true
            logContainer.syncLogText()
            Qt.callLater(logContainer.scrollLogsToBottom)
        } else {
            logContainer.programmaticScroll = true
            logTextArea.text = ""
            logContainer.renderedLogCount = 0
            logContainer.renderedLogSeq = 0
            logContainer.lastRenderedFirstLine = ""
            logContainer.programmaticScroll = false
        }
    }

    header: Item {
        implicitHeight: headerCol.implicitHeight + 18
        ColumnLayout {
            id: headerCol
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.leftMargin: 18
            anchors.rightMargin: 18
            anchors.topMargin: 12
            spacing: 2

            RowLayout {
                Layout.fillWidth: true
                spacing: 12
                Label {
                    text: qsTr("Fleet Updates")
                    textFormat: Text.PlainText
                    font.pixelSize: 19
                    font.bold: true
                    color: dialog.textPrimary
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
                Label {
                    objectName: "headerTargetLabel"
                    visible: UpdateManager.targetSunshineVersion.length > 0 || UpdateManager.targetSunshineCommitShort.length > 0
                    text: qsTr("Target origin/main: %1").arg(dialog.formatVersionWithCommit(
                              UpdateManager.targetSunshineVersion,
                              UpdateManager.targetSunshineCommitShort,
                              ""))
                    textFormat: Text.PlainText
                    font.pixelSize: 12
                    font.family: dialog.monoFontFamily
                    color: dialog.accentColor
                    Layout.alignment: Qt.AlignVCenter
                }
            }

            Label {
                visible: UpdateManager.targetSunshineSubject.length > 0 || UpdateManager.buildHostSsh.length > 0
                text: (UpdateManager.buildHostSsh.length > 0
                       ? qsTr("Build host: %1").arg(UpdateManager.buildHostSsh)
                       : "") +
                      (UpdateManager.buildHostSsh.length > 0 && UpdateManager.targetSunshineSubject.length > 0 ? "  ·  " : "") +
                      UpdateManager.targetSunshineSubject
                textFormat: Text.PlainText
                font.pixelSize: 12
                color: dialog.textMuted
                elide: Text.ElideRight
                Layout.fillWidth: true
            }
        }
    }

    contentItem: ColumnLayout {
        clip: true
        spacing: 8

        InlineNoticeBanner {
            Layout.fillWidth: true
            visible: UpdateManager.hasRunningStream || dialog.extraActiveStream
            severity: "warning"
            text: qsTr("Active stream detected. Updating a host restarts Sunshine on that host; updating Moonlight will stop open stream windows and relaunch.")
        }

        ScrollView {
            id: lastErrorScroll
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(96, lastErrorBanner.implicitHeight)
            Layout.maximumHeight: 96
            visible: UpdateManager.lastError.length > 0
            clip: true
            contentWidth: availableWidth
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
            ScrollBar.vertical.policy: lastErrorBanner.implicitHeight > 96 ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff

            InlineNoticeBanner {
                id: lastErrorBanner
                width: lastErrorScroll.availableWidth
                severity: "warning"
                text: UpdateManager.lastError
            }
        }

        ScrollView {
            id: hostsScrollView
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 80
            clip: true
            contentWidth: availableWidth
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
            ScrollBar.vertical.policy: ScrollBar.AsNeeded

            ColumnLayout {
                id: hostsListColumn
                width: Math.max(200, hostsScrollView.availableWidth - 16)
                spacing: 6

                Label {
                    text: qsTr("Linux Sunshine Hosts")
                    textFormat: Text.PlainText
                    font.bold: true
                    font.pixelSize: 13
                    color: dialog.textMuted
                }

                Label {
                    visible: UpdateManager.hosts.length === 0
                    text: UpdateManager.checking
                          ? qsTr("Discovering configured hosts...")
                          : qsTr("No hosts discovered yet. Click Refresh or pair a host first.")
                    textFormat: Text.PlainText
                    font.pixelSize: 12
                    color: dialog.textMuted
                    Layout.fillWidth: true
                }

                Repeater {
                    model: UpdateManager.hosts
                    delegate: Rectangle {
                        id: hostCard
                        readonly property string hostKey: dialog.primaryKeyForHost(modelData)
                        readonly property string hostOs: (modelData.hostOs || "").toLowerCase()
                        readonly property bool isWindowsHost: hostOs === "windows"
                        readonly property bool isMacHost: hostOs === "macos"
                        readonly property bool isNonLinuxHost: isWindowsHost || isMacHost
                        readonly property bool isOfflineHost: dialog.isOfflineHost(modelData)
                        readonly property string hostOsLabel: isWindowsHost ? qsTr("Windows") : (isMacHost ? qsTr("macOS") : "")
                        readonly property bool editingSsh: !isNonLinuxHost && dialog.editingHostKey.length > 0 && dialog.editingHostKey === hostKey
                        readonly property string hostDeployStatus: modelData.deployStatus || ""

                        Layout.fillWidth: true
                        implicitHeight: hostInner.implicitHeight + 14
                        radius: 8
                        color: dialog.bgCard
                        border.width: 1
                        border.color: dialog.borderColor
                        opacity: hostCard.isOfflineHost ? 0.72 : 1.0

                        ColumnLayout {
                            id: hostInner
                            readonly property int contentInset: hostCheckBox.implicitWidth + 8

                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.top: parent.top
                            anchors.leftMargin: 12
                            anchors.rightMargin: 12
                            anchors.topMargin: 7
                            spacing: 4

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 8

                                CheckBox {
                                    id: hostCheckBox
                                    objectName: "hostCheckBox"
                                    checked: !hostCard.isNonLinuxHost && !hostCard.isOfflineHost && modelData.selected !== false
                                    enabled: !hostCard.isNonLinuxHost && !hostCard.isOfflineHost && !UpdateManager.updating
                                    padding: 0
                                    topPadding: 0
                                    bottomPadding: 0
                                    leftPadding: 0
                                    rightPadding: 0
                                    Layout.alignment: Qt.AlignVCenter
                                    onClicked: UpdateManager.setHostSelected(hostCard.hostKey, checked)
                                }

                                Label {
                                    text: modelData.name || modelData.hostIp || ""
                                    textFormat: Text.PlainText
                                    font.bold: true
                                    font.pixelSize: 14
                                    color: dialog.textPrimary
                                    elide: Text.ElideRight
                                    Layout.minimumWidth: 0
                                    Layout.maximumWidth: 220
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                Label {
                                    text: modelData.hostIp || ""
                                    textFormat: Text.PlainText
                                    font.pixelSize: 12
                                    font.family: dialog.monoFontFamily
                                    color: dialog.textMuted
                                    elide: Text.ElideRight
                                    Layout.minimumWidth: 0
                                    Layout.maximumWidth: 180
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                Rectangle {
                                    objectName: "hostOsBadge"
                                    visible: hostCard.isNonLinuxHost
                                    radius: 4
                                    color: dialog.isDarkTheme ? "#21262d" : "#eaeef2"
                                    border.width: 1
                                    border.color: dialog.borderColor
                                    implicitWidth: hostOsBadgeLabel.implicitWidth + 10
                                    implicitHeight: hostOsBadgeLabel.implicitHeight + 4
                                    Layout.alignment: Qt.AlignVCenter

                                    Label {
                                        id: hostOsBadgeLabel
                                        objectName: "hostOsBadgeLabel"
                                        anchors.centerIn: parent
                                        text: hostCard.hostOsLabel
                                        textFormat: Text.PlainText
                                        font.pixelSize: 10
                                        font.bold: true
                                        color: dialog.textMuted
                                    }
                                }

                                Rectangle {
                                    objectName: "hostOfflineBadge"
                                    visible: hostCard.isOfflineHost
                                    radius: 4
                                    color: dialog.isDarkTheme ? "#21262d" : "#eaeef2"
                                    border.width: 1
                                    border.color: dialog.borderColor
                                    implicitWidth: hostOfflineBadgeLabel.implicitWidth + 10
                                    implicitHeight: hostOfflineBadgeLabel.implicitHeight + 4
                                    Layout.alignment: Qt.AlignVCenter

                                    Label {
                                        id: hostOfflineBadgeLabel
                                        objectName: "hostOfflineBadgeLabel"
                                        anchors.centerIn: parent
                                        text: qsTr("Offline")
                                        textFormat: Text.PlainText
                                        font.pixelSize: 10
                                        font.bold: true
                                        color: dialog.textMuted
                                    }
                                }

                                Label {
                                    objectName: "hostOnlineStatusLabel"
                                    visible: modelData.online === true || (!hostCard.isNonLinuxHost && modelData.reachable === true)
                                    text: modelData.online === true ? qsTr("Online") : qsTr("SSH Ready")
                                    textFormat: Text.PlainText
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: modelData.online === true ? dialog.successColor : dialog.warnColor
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                Label {
                                    visible: modelData.streaming === true
                                    text: qsTr("Streaming")
                                    textFormat: Text.PlainText
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: dialog.warnColor
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                Label {
                                    visible: modelData.pqTlsOk === true
                                    text: qsTr("PQ-TLS")
                                    textFormat: Text.PlainText
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: dialog.accentColor
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                Item {
                                    Layout.fillWidth: true
                                }

                                ToolButton {
                                    id: hostCancelBtn
                                    objectName: "hostCancelBtn"
                                    visible: UpdateManager.updating &&
                                             (hostCard.hostDeployStatus === "pending" ||
                                              hostCard.hostDeployStatus === "running" ||
                                              hostCard.hostDeployStatus === "cancelling")
                                    enabled: !UpdateManager.cancelling && hostCard.hostDeployStatus !== "cancelling"
                                    text: hostCard.hostDeployStatus === "cancelling" ? qsTr("Cancelling...") : qsTr("Cancel")
                                    font.pixelSize: 11
                                    implicitHeight: 22
                                    topPadding: 1
                                    bottomPadding: 1
                                    leftPadding: 6
                                    rightPadding: 6
                                    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                                    contentItem: Label {
                                        text: hostCancelBtn.text
                                        textFormat: Text.PlainText
                                        font: hostCancelBtn.font
                                        color: hostCancelBtn.enabled ? dialog.dangerColor : dialog.textMuted
                                        horizontalAlignment: Text.AlignHCenter
                                        verticalAlignment: Text.AlignVCenter
                                    }
                                    onClicked: UpdateManager.cancelTarget(hostCard.hostKey)
                                }

                                CircularProgressRing {
                                    id: hostProgressRing
                                    objectName: "hostProgressRing"
                                    visible: hostCard.hostDeployStatus.length > 0 && hostCard.hostDeployStatus !== "info"
                                    progress: modelData.deployProgress !== undefined ? modelData.deployProgress : 0
                                    trackColor: dialog.progressTrackColor
                                    fillColor: dialog.progressRingFillColor(hostCard.hostDeployStatus)
                                    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                                }

                                Rectangle {
                                    visible: hostCard.hostDeployStatus.length > 0 && hostCard.hostDeployStatus !== "info"
                                    radius: 4
                                    color: dialog.deployStatusBg(hostCard.hostDeployStatus)
                                    border.width: 1
                                    border.color: dialog.deployStatusBorder(hostCard.hostDeployStatus)
                                    implicitWidth: hostDeployStatusLabel.implicitWidth + 12
                                    implicitHeight: hostDeployStatusLabel.implicitHeight + 4
                                    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter

                                    Label {
                                        id: hostDeployStatusLabel
                                        objectName: "hostDeployStatusLabel"
                                        anchors.centerIn: parent
                                        text: hostCard.hostDeployStatus.toUpperCase()
                                        textFormat: Text.PlainText
                                        font.pixelSize: 10
                                        font.bold: true
                                        color: dialog.deployStatusColor(hostCard.hostDeployStatus)
                                    }
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                Layout.leftMargin: hostInner.contentInset
                                spacing: 8

                                Label {
                                    objectName: "hostVersionLabel"
                                    text: qsTr("Current: %1 -> Target: %2")
                                          .arg(dialog.formatVersionWithCommit(
                                                   modelData.currentVersion,
                                                   modelData.currentCommitShort,
                                                   qsTr("unknown")))
                                          .arg(dialog.formatVersionWithCommit(
                                                   modelData.targetVersion || UpdateManager.targetSunshineVersion,
                                                   modelData.targetCommitShort || UpdateManager.targetSunshineCommitShort,
                                                   UpdateManager.checking ? qsTr("checking") : qsTr("unknown")))
                                    textFormat: Text.PlainText
                                    font.pixelSize: 12
                                    font.family: dialog.monoFontFamily
                                    color: dialog.textMuted
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                Label {
                                    objectName: "hostStatusLabel"
                                    readonly property string effectiveTargetCommit: modelData.targetCommit || UpdateManager.targetSunshineCommit || ""
                                    readonly property bool hasTargetAndCurrent: !!(effectiveTargetCommit.length > 0 &&
                                                                                   modelData.currentCommit && modelData.currentCommit.length > 0)
                                    readonly property bool isOffline: hostCard.isOfflineHost
                                    readonly property bool hasHostError: !isOffline && !!(modelData.error && modelData.error.length > 0)
                                    readonly property string commitRelation: modelData.commitRelation || ""
                                    readonly property bool isAhead: !isOffline && !hasHostError && modelData.updateAvailable === false && hasTargetAndCurrent && commitRelation === "ahead"
                                    readonly property bool isDiverged: !isOffline && !hasHostError && modelData.updateAvailable === false && hasTargetAndCurrent && commitRelation === "diverged"
                                    readonly property bool isUnknownRelation: !isOffline && !hasHostError && modelData.updateAvailable === false && hasTargetAndCurrent && commitRelation === "unknown"
                                    readonly property bool isUpToDate: !isOffline && modelData.updateAvailable === false && hasTargetAndCurrent && !hasHostError && !isAhead && !isDiverged && !isUnknownRelation
                                    text: isOffline
                                          ? qsTr("Offline")
                                          : (hasHostError
                                             ? qsTr("Error")
                                             : (modelData.updateAvailable === true
                                                ? qsTr("Update available")
                                                : (isAhead
                                                   ? qsTr("Ahead")
                                                   : (isDiverged
                                                      ? qsTr("Diverged")
                                                      : (isUnknownRelation
                                                         ? qsTr("Unknown")
                                                         : (isUpToDate
                                                            ? qsTr("Up to date")
                                                            : (UpdateManager.checking ? qsTr("Checking...") : qsTr("Unknown"))))))))
                                    textFormat: Text.PlainText
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: isOffline
                                           ? dialog.textMuted
                                           : (hasHostError
                                              ? dialog.dangerColor
                                              : ((isUpToDate || isAhead)
                                                 ? dialog.successColor
                                                 : (modelData.updateAvailable === true ? dialog.accentColor : dialog.textMuted)))
                                    horizontalAlignment: Text.AlignRight
                                    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                                }
                            }

                            RowLayout {
                                objectName: "hostSshRow"
                                visible: !hostCard.isNonLinuxHost
                                Layout.fillWidth: true
                                Layout.leftMargin: hostInner.contentInset
                                spacing: 8

                                Label {
                                    readonly property bool hasSshTarget: !!(modelData.sshTarget && modelData.sshTarget.length > 0)
                                    readonly property bool sshAutoMatchFailed: !hasSshTarget &&
                                                                               UpdateManager.installerAvailable &&
                                                                               !UpdateManager.checking &&
                                                                               modelData.statusChecked === true
                                    visible: !hostCard.editingSsh || UpdateManager.updating
                                    text: hasSshTarget
                                          ? qsTr("SSH: %1").arg(modelData.sshTarget)
                                          : (UpdateManager.checking
                                             ? qsTr("SSH: checking...")
                                             : (!UpdateManager.installerAvailable
                                                ? qsTr("SSH: installer unavailable")
                                                : (sshAutoMatchFailed ? qsTr("SSH: (auto-match failed)") : qsTr("SSH: not checked"))))
                                    textFormat: Text.PlainText
                                    font.pixelSize: 12
                                    font.family: dialog.monoFontFamily
                                    color: sshAutoMatchFailed ? dialog.dangerColor : dialog.textMuted
                                    elide: Text.ElideRight
                                    Layout.minimumWidth: 0
                                    Layout.maximumWidth: 260
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                ToolButton {
                                    id: editSshBtn
                                    visible: !hostCard.editingSsh && !UpdateManager.updating
                                    enabled: !UpdateManager.checking && !UpdateManager.updating && !UpdateManager.savingHost
                                    text: qsTr("Edit SSH")
                                    font.pixelSize: 11
                                    implicitHeight: 24
                                    topPadding: 2
                                    bottomPadding: 2
                                    leftPadding: 6
                                    rightPadding: 6
                                    Layout.alignment: Qt.AlignVCenter
                                    contentItem: Label {
                                        text: editSshBtn.text
                                        textFormat: Text.PlainText
                                        font: editSshBtn.font
                                        color: editSshBtn.enabled ? dialog.accentColor : dialog.textMuted
                                        horizontalAlignment: Text.AlignHCenter
                                        verticalAlignment: Text.AlignVCenter
                                    }
                                    onClicked: {
                                        var initial = modelData.sshTarget || ""
                                        dialog.editingSshDraft = initial
                                        sshInput.text = initial
                                        dialog.editingHostKey = hostCard.hostKey
                                        sshInput.forceActiveFocus()
                                    }
                                }

                                TextField {
                                    id: sshInput
                                    visible: hostCard.editingSsh && !UpdateManager.updating
                                    enabled: !UpdateManager.checking && !UpdateManager.updating && !UpdateManager.savingHost
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 90
                                    Layout.preferredWidth: 190
                                    Layout.maximumWidth: 240
                                    Layout.alignment: Qt.AlignVCenter
                                    placeholderText: qsTr("ssh-alias or user@host")
                                    font.pixelSize: 12
                                    Component.onCompleted: {
                                        if (hostCard.editingSsh) {
                                            text = dialog.editingSshDraft
                                            cursorPosition = text.length
                                            forceActiveFocus()
                                        }
                                    }
                                    onTextEdited: dialog.editingSshDraft = text
                                    Keys.onReturnPressed: if (saveSshBtn.enabled) saveSshBtn.clicked()
                                    Keys.onEnterPressed: if (saveSshBtn.enabled) saveSshBtn.clicked()
                                    Keys.onEscapePressed: {
                                        event.accepted = true
                                        cancelSshBtn.clicked()
                                    }
                                }

                                Button {
                                    id: saveSshBtn
                                    visible: hostCard.editingSsh && !UpdateManager.updating
                                    enabled: !UpdateManager.checking && !UpdateManager.updating && !UpdateManager.savingHost
                                    text: qsTr("Save")
                                    implicitHeight: 28
                                    topInset: 0
                                    bottomInset: 0
                                    topPadding: 2
                                    bottomPadding: 2
                                    Layout.alignment: Qt.AlignVCenter
                                    onClicked: {
                                        var draft = dialog.editingSshDraft
                                        UpdateManager.saveHostSshTarget(modelData.uuid || "", modelData.hostIp || "", draft)
                                    }
                                }

                                Button {
                                    id: cancelSshBtn
                                    visible: hostCard.editingSsh && !UpdateManager.updating
                                    enabled: !UpdateManager.savingHost
                                    text: qsTr("Cancel")
                                    implicitHeight: 28
                                    topInset: 0
                                    bottomInset: 0
                                    topPadding: 2
                                    bottomPadding: 2
                                    Layout.alignment: Qt.AlignVCenter
                                    onClicked: {
                                        dialog.editingHostKey = ""
                                        dialog.editingSshDraft = ""
                                        sshInput.text = ""
                                    }
                                }

                                Label {
                                    visible: !hostCard.editingSsh && !!(modelData.installDir && modelData.installDir.length > 0)
                                    text: modelData.installDir || ""
                                    textFormat: Text.PlainText
                                    font.pixelSize: 11
                                    font.family: dialog.monoFontFamily
                                    color: dialog.textMuted
                                    elide: Text.ElideMiddle
                                    horizontalAlignment: Text.AlignRight
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                                }

                                Item {
                                    visible: hostCard.editingSsh || !(modelData.installDir && modelData.installDir.length > 0)
                                    Layout.fillWidth: true
                                }
                            }

                            Label {
                                objectName: "hostErrorOrDeployLabel"
                                readonly property string hostErrText: modelData.error || ""
                                readonly property string hostDeployMsg: modelData.deployMessage || ""
                                visible: !hostCard.isOfflineHost && (hostErrText.length > 0 || hostDeployMsg.length > 0)
                                Layout.fillWidth: true
                                Layout.leftMargin: hostInner.contentInset
                                wrapMode: Text.Wrap
                                textFormat: Text.PlainText
                                font.pixelSize: 11
                                color: (hostErrText.length > 0 ||
                                        hostCard.hostDeployStatus === "failed" ||
                                        hostCard.hostDeployStatus === "rolled_back" ||
                                        hostCard.hostDeployStatus === "error")
                                       ? dialog.dangerColor
                                       : (hostCard.hostDeployStatus === "skipped"
                                          ? dialog.warnColor
                                          : dialog.textMuted)
                                text: hostErrText.length > 0
                                      ? ((hostDeployMsg.length > 0 && hostDeployMsg !== hostErrText)
                                         ? (hostDeployMsg + "\n" + hostErrText)
                                         : hostErrText)
                                      : hostDeployMsg
                            }
                        }
                    }
                }

                Label {
                    visible: dialog.isMacOs
                    text: qsTr("Local Mac Client")
                    textFormat: Text.PlainText
                    font.bold: true
                    font.pixelSize: 13
                    color: dialog.textMuted
                    Layout.topMargin: 4
                }

                Rectangle {
                    id: clientCard
                    readonly property string clientDeployStatus: UpdateManager.clientStatus.deployStatus || ""

                    visible: dialog.isMacOs
                    Layout.fillWidth: true
                    implicitHeight: clientInner.implicitHeight + 14
                    radius: 8
                    color: dialog.bgCard
                    border.width: 1
                    border.color: dialog.borderColor

                    ColumnLayout {
                        id: clientInner
                        readonly property int contentInset: includeClientBox.implicitWidth + 8

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.leftMargin: 12
                        anchors.rightMargin: 12
                        anchors.topMargin: 7
                        spacing: 4

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 8

                            CheckBox {
                                id: includeClientBox
                                checked: dialog.isMacOs
                                enabled: dialog.isMacOs && !UpdateManager.updating
                                padding: 0
                                topPadding: 0
                                bottomPadding: 0
                                leftPadding: 0
                                rightPadding: 0
                                Layout.alignment: Qt.AlignVCenter
                            }

                            Label {
                                text: qsTr("Moonlight Secure Desktop.app")
                                textFormat: Text.PlainText
                                font.bold: true
                                font.pixelSize: 14
                                color: dialog.textPrimary
                                elide: Text.ElideRight
                                Layout.minimumWidth: 0
                                Layout.maximumWidth: 320
                                Layout.alignment: Qt.AlignVCenter
                            }

                            Label {
                                visible: UpdateManager.clientStatus.clientDirty === true
                                text: qsTr("Dirty dev build")
                                textFormat: Text.PlainText
                                font.pixelSize: 11
                                font.bold: true
                                color: dialog.warnColor
                                Layout.alignment: Qt.AlignVCenter
                            }

                            Item {
                                Layout.fillWidth: true
                            }

                            ToolButton {
                                id: clientCancelBtn
                                objectName: "clientCancelBtn"
                                visible: UpdateManager.updating &&
                                         (clientCard.clientDeployStatus === "pending" ||
                                          clientCard.clientDeployStatus === "running" ||
                                          clientCard.clientDeployStatus === "cancelling")
                                enabled: !UpdateManager.cancelling && clientCard.clientDeployStatus !== "cancelling"
                                text: clientCard.clientDeployStatus === "cancelling" ? qsTr("Cancelling...") : qsTr("Cancel")
                                font.pixelSize: 11
                                implicitHeight: 22
                                topPadding: 1
                                bottomPadding: 1
                                leftPadding: 6
                                rightPadding: 6
                                Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                                contentItem: Label {
                                    text: clientCancelBtn.text
                                    textFormat: Text.PlainText
                                    font: clientCancelBtn.font
                                    color: clientCancelBtn.enabled ? dialog.dangerColor : dialog.textMuted
                                    horizontalAlignment: Text.AlignHCenter
                                    verticalAlignment: Text.AlignVCenter
                                }
                                onClicked: UpdateManager.cancelTarget("client")
                            }

                            CircularProgressRing {
                                id: clientProgressRing
                                objectName: "clientProgressRing"
                                visible: clientCard.clientDeployStatus.length > 0 && clientCard.clientDeployStatus !== "info"
                                progress: UpdateManager.clientStatus.deployProgress !== undefined ? UpdateManager.clientStatus.deployProgress : 0
                                trackColor: dialog.progressTrackColor
                                fillColor: dialog.progressRingFillColor(clientCard.clientDeployStatus)
                                Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                            }

                            Rectangle {
                                visible: clientCard.clientDeployStatus.length > 0 && clientCard.clientDeployStatus !== "info"
                                radius: 4
                                color: dialog.deployStatusBg(clientCard.clientDeployStatus)
                                border.width: 1
                                border.color: dialog.deployStatusBorder(clientCard.clientDeployStatus)
                                implicitWidth: clientDeployStatusLabel.implicitWidth + 12
                                implicitHeight: clientDeployStatusLabel.implicitHeight + 4
                                Layout.alignment: Qt.AlignRight | Qt.AlignVCenter

                                Label {
                                    id: clientDeployStatusLabel
                                    anchors.centerIn: parent
                                    text: clientCard.clientDeployStatus.toUpperCase()
                                    textFormat: Text.PlainText
                                    font.pixelSize: 10
                                    font.bold: true
                                    color: dialog.deployStatusColor(clientCard.clientDeployStatus)
                                }
                            }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            Layout.leftMargin: clientInner.contentInset
                            spacing: 8

                            Label {
                                objectName: "clientVersionLabel"
                                text: qsTr("Current: %1 -> Target: %2")
                                      .arg(dialog.formatVersionWithCommit(
                                               UpdateManager.clientStatus.currentVersion,
                                               UpdateManager.clientStatus.currentCommitShort,
                                               qsTr("unknown")))
                                      .arg(dialog.formatVersionWithCommit(
                                               UpdateManager.clientStatus.targetVersion || UpdateManager.targetClientVersion,
                                               UpdateManager.clientStatus.targetCommitShort || UpdateManager.targetClientCommitShort,
                                               UpdateManager.checking ? qsTr("checking") : qsTr("unknown")))
                                textFormat: Text.PlainText
                                font.pixelSize: 12
                                font.family: dialog.monoFontFamily
                                color: dialog.textMuted
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                Layout.alignment: Qt.AlignVCenter
                            }

                            Label {
                                objectName: "clientStatusLabel"
                                readonly property string effectiveTargetCommit: UpdateManager.clientStatus.targetCommit || UpdateManager.targetClientCommit || ""
                                readonly property bool hasTargetAndCurrent: !!(effectiveTargetCommit.length > 0 &&
                                                                               UpdateManager.clientStatus.currentCommit && UpdateManager.clientStatus.currentCommit.length > 0)
                                readonly property bool hasClientError: !!(UpdateManager.clientStatus.error && UpdateManager.clientStatus.error.length > 0)
                                readonly property string commitRelation: UpdateManager.clientStatus.commitRelation || ""
                                readonly property bool isAhead: !hasClientError && UpdateManager.clientStatus.updateAvailable === false && hasTargetAndCurrent && commitRelation === "ahead"
                                readonly property bool isDiverged: !hasClientError && UpdateManager.clientStatus.updateAvailable === false && hasTargetAndCurrent && commitRelation === "diverged"
                                readonly property bool isUnknownRelation: !hasClientError && UpdateManager.clientStatus.updateAvailable === false && hasTargetAndCurrent && commitRelation === "unknown"
                                readonly property bool isUpToDate: UpdateManager.clientStatus.updateAvailable === false && hasTargetAndCurrent && !hasClientError && !isAhead && !isDiverged && !isUnknownRelation
                                text: hasClientError
                                      ? qsTr("Error")
                                      : (UpdateManager.clientStatus.updateAvailable === true
                                         ? qsTr("Update available")
                                         : (isAhead
                                            ? qsTr("Ahead")
                                            : (isDiverged
                                               ? qsTr("Diverged")
                                               : (isUnknownRelation
                                                  ? qsTr("Unknown")
                                                  : (isUpToDate
                                                     ? qsTr("Up to date")
                                                     : (UpdateManager.checking
                                                        ? qsTr("Checking...")
                                                        : qsTr("Unknown")))))))
                                textFormat: Text.PlainText
                                font.pixelSize: 11
                                font.bold: true
                                color: hasClientError
                                       ? dialog.dangerColor
                                       : ((isUpToDate || isAhead)
                                          ? dialog.successColor
                                          : (UpdateManager.clientStatus.updateAvailable === true ? dialog.accentColor : dialog.textMuted))
                                horizontalAlignment: Text.AlignRight
                                Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                            }
                        }

                        Label {
                            visible: (UpdateManager.clientStatus.installedPath || "").length > 0
                            Layout.fillWidth: true
                            Layout.leftMargin: clientInner.contentInset
                            elide: Text.ElideMiddle
                            font.pixelSize: 11
                            font.family: dialog.monoFontFamily
                            color: dialog.textMuted
                            text: UpdateManager.clientStatus.installedPath || ""
                            textFormat: Text.PlainText
                        }

                        Label {
                            readonly property string clientErrText: UpdateManager.clientStatus.error || ""
                            readonly property string clientDeployMsg: UpdateManager.clientStatus.deployMessage || ""
                            visible: clientErrText.length > 0 || clientDeployMsg.length > 0
                            Layout.fillWidth: true
                            Layout.leftMargin: clientInner.contentInset
                            wrapMode: Text.Wrap
                            font.pixelSize: 11
                            color: (clientErrText.length > 0 ||
                                    clientCard.clientDeployStatus === "failed" ||
                                    clientCard.clientDeployStatus === "rolled_back" ||
                                    clientCard.clientDeployStatus === "error")
                                   ? dialog.dangerColor
                                   : dialog.textMuted
                            text: clientErrText.length > 0
                                  ? ((clientDeployMsg.length > 0 && clientDeployMsg !== clientErrText)
                                     ? (clientDeployMsg + "\n" + clientErrText)
                                     : clientErrText)
                                  : clientDeployMsg
                            textFormat: Text.PlainText
                        }
                    }
                }

                CheckBox {
                    id: runHostTestsBox
                    Layout.fillWidth: true
                    checked: false
                    enabled: !UpdateManager.updating
                    padding: 0
                    topPadding: 2
                    bottomPadding: 2
                    leftPadding: 0
                    rightPadding: 0
                    text: qsTr("Also run Sunshine host C++/Web UI tests before deploying (slower)")
                    font.pixelSize: 12
                    contentItem: Label {
                        text: runHostTestsBox.text
                        textFormat: Text.PlainText
                        font: runHostTestsBox.font
                        color: runHostTestsBox.enabled ? dialog.textPrimary : dialog.textMuted
                        wrapMode: Text.WordWrap
                        leftPadding: runHostTestsBox.indicator.width + runHostTestsBox.spacing
                        verticalAlignment: Text.AlignVCenter
                    }
                }
            }
        }

        Rectangle {
            Layout.fillWidth: true
            height: 1
            color: dialog.borderColor
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 6

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    readonly property string normalizedStage: (UpdateManager.currentStage || "").replace(/\s+/g, " ").trim()
                    text: normalizedStage.length > 0 ? normalizedStage : qsTr("Ready")
                    textFormat: Text.PlainText
                    font.pixelSize: 12
                    color: dialog.textPrimary
                    elide: Text.ElideRight
                    maximumLineCount: 1
                    clip: true
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.alignment: Qt.AlignVCenter
                }

                ToolButton {
                    id: showLogsBtn
                    text: dialog.showLogs ? qsTr("Hide Log") : qsTr("Show Log (%1)").arg(UpdateManager.logLines.length)
                    font.pixelSize: 11
                    implicitHeight: 26
                    topPadding: 2
                    bottomPadding: 2
                    leftPadding: 8
                    rightPadding: 8
                    Layout.minimumWidth: implicitWidth
                    Layout.alignment: Qt.AlignVCenter
                    contentItem: Label {
                        text: showLogsBtn.text
                        textFormat: Text.PlainText
                        font: showLogsBtn.font
                        color: dialog.accentColor
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    onClicked: dialog.showLogs = !dialog.showLogs
                }
            }

            ProgressBar {
                Layout.fillWidth: true
                indeterminate: UpdateManager.checking
                from: 0
                to: 100
                value: UpdateManager.overallProgress
            }

            Rectangle {
                id: logContainer
                objectName: "fleetLogContainer"
                Layout.fillWidth: true
                Layout.topMargin: 4
                Layout.preferredHeight: dialog.showLogs
                                        ? Math.min(140, Math.max(86, Math.round(dialog.availableHeight * 0.21)))
                                        : 0
                Layout.minimumHeight: dialog.showLogs ? 86 : 0
                visible: dialog.showLogs
                radius: 6
                color: dialog.bgLog
                border.width: 1
                border.color: dialog.borderColor
                clip: true

                property bool autoScrollLogs: true
                property bool programmaticScroll: false
                property real lastLogContentY: 0
                property int renderedLogCount: 0
                property int renderedLogSeq: 0
                property string lastRenderedFirstLine: ""

                readonly property var logFlickable: logScrollView.contentItem
                readonly property real logContentY: (logFlickable && logFlickable.contentY !== undefined)
                                                    ? logFlickable.contentY : 0
                readonly property real logContentH: (logFlickable && logFlickable.contentHeight !== undefined)
                                                    ? logFlickable.contentHeight : 0

                function maxLogY() {
                    if (!logFlickable) {
                        return 0
                    }
                    return Math.max(0, Math.max(logFlickable.contentHeight, logTextArea.implicitHeight) - logFlickable.height)
                }

                function scrollLogsToBottom() {
                    if (!dialog.showLogs || !logFlickable || logFlickable.contentHeight === undefined) {
                        return
                    }
                    var maxY = maxLogY()
                    programmaticScroll = true
                    logFlickable.contentY = maxY
                    lastLogContentY = maxY
                    programmaticScroll = false
                }

                function syncLogText() {
                    if (!dialog.showLogs) {
                        return
                    }
                    var lines = UpdateManager.logLines || []
                    var seq = UpdateManager.logSequence
                    var keepBottom = autoScrollLogs
                    var savedY = logFlickable ? logFlickable.contentY : 0
                    programmaticScroll = true

                    if (lines.length < 300 &&
                            renderedLogCount > 0 &&
                            lines.length > renderedLogCount &&
                            (seq - renderedLogSeq) === (lines.length - renderedLogCount) &&
                            lines[0] === lastRenderedFirstLine) {
                        var delta = lines.slice(renderedLogCount).join("\n")
                        if (logTextArea.text.length > 0 && delta.length > 0) {
                            logTextArea.append(delta)
                        } else if (delta.length > 0) {
                            logTextArea.text = lines.join("\n")
                        }
                        renderedLogCount = lines.length
                        renderedLogSeq = seq
                    } else {
                        var hadSelection = logTextArea.selectedText.length > 0
                        var selStart = logTextArea.selectionStart
                        var selEnd = logTextArea.selectionEnd
                        var nextText = lines.join("\n")
                        if (logTextArea.text !== nextText) {
                            logTextArea.text = nextText
                        }
                        if (hadSelection) {
                            var maxPos = logTextArea.length
                            logTextArea.select(Math.min(selStart, maxPos), Math.min(selEnd, maxPos))
                        }
                        renderedLogCount = lines.length
                        renderedLogSeq = seq
                        lastRenderedFirstLine = lines.length > 0 ? lines[0] : ""
                    }

                    if (keepBottom) {
                        var targetY = maxLogY()
                        if (logFlickable) {
                            logFlickable.contentY = targetY
                            lastLogContentY = targetY
                        }
                        Qt.callLater(scrollLogsToBottom)
                    } else {
                        var clampedY = Math.min(savedY, maxLogY())
                        if (logFlickable) {
                            logFlickable.contentY = clampedY
                            lastLogContentY = clampedY
                        }
                        Qt.callLater(function() {
                            if (!logContainer.autoScrollLogs && logContainer.logFlickable && dialog.showLogs) {
                                logContainer.programmaticScroll = true
                                var restored = Math.min(savedY, logContainer.maxLogY())
                                logContainer.logFlickable.contentY = restored
                                logContainer.lastLogContentY = restored
                                logContainer.programmaticScroll = false
                            }
                        })
                    }
                    programmaticScroll = false
                }

                onLogContentHChanged: {
                    if (!dialog.showLogs || !logFlickable) {
                        return
                    }
                    if (Math.max(logContentH, logTextArea.implicitHeight) <= logFlickable.height + 1) {
                        autoScrollLogs = true
                    }
                    if (autoScrollLogs) {
                        Qt.callLater(scrollLogsToBottom)
                    }
                }

                onLogContentYChanged: {
                    if (!dialog.showLogs || !logFlickable || programmaticScroll) {
                        return
                    }
                    var maxY = maxLogY()
                    if (maxY <= 1 || logContentY >= maxY - 12) {
                        autoScrollLogs = true
                    } else {
                        autoScrollLogs = false
                    }
                    lastLogContentY = logContentY
                }

                ScrollView {
                    id: logScrollView
                    objectName: "fleetLogScrollView"
                    anchors.fill: parent
                    anchors.margins: 1
                    clip: true
                    contentWidth: availableWidth
                    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                    ScrollBar.vertical.policy: ScrollBar.AsNeeded

                    TextArea {
                        id: logTextArea
                        objectName: "fleetLogTextArea"
                        width: logScrollView.availableWidth
                        readOnly: true
                        selectByMouse: true
                        wrapMode: TextArea.Wrap
                        textFormat: TextEdit.PlainText
                        font.family: dialog.monoFontFamily
                        font.pixelSize: 11
                        color: dialog.textPrimary
                        topPadding: 8
                        bottomPadding: 8
                        leftPadding: 10
                        rightPadding: 18
                        background: null

                        onImplicitHeightChanged: {
                            if (dialog.showLogs && logContainer.autoScrollLogs) {
                                Qt.callLater(logContainer.scrollLogsToBottom)
                            }
                        }
                    }
                }
            }
        }
    }

    footer: DialogButtonBox {
        background: null
        topPadding: 4
        bottomPadding: 12
        leftPadding: 18
        rightPadding: 18
        spacing: 8

        Button {
            id: refreshBtn
            text: qsTr("Refresh")
            enabled: !UpdateManager.checking && !UpdateManager.updating && !UpdateManager.savingHost
            flat: false
            implicitHeight: 34
            leftPadding: 14
            rightPadding: 14
            Keys.onReturnPressed: if (enabled) clicked()
            Keys.onEnterPressed: if (enabled) clicked()
            Keys.onRightPressed: nextItemInFocusChain(true).forceActiveFocus(Qt.TabFocus)
            Keys.onLeftPressed: nextItemInFocusChain(false).forceActiveFocus(Qt.TabFocus)
            background: Rectangle {
                radius: 6
                color: refreshBtn.enabled
                       ? (refreshBtn.down ? dialog.borderColor : (refreshBtn.hovered ? dialog.bgCard : "transparent"))
                       : (dialog.isDarkTheme ? "#252932" : "#f3f4f6")
                border.width: refreshBtn.visualFocus ? 2 : 1
                border.color: refreshBtn.visualFocus ? dialog.accentColor : dialog.borderColor
            }
            contentItem: Label {
                text: refreshBtn.text
                textFormat: Text.PlainText
                font: refreshBtn.font
                color: refreshBtn.enabled ? dialog.textPrimary : dialog.textMuted
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
            onClicked: UpdateManager.checkForUpdates()
        }

        Button {
            id: cancelOrCloseBtn
            text: UpdateManager.cancelling
                  ? qsTr("Cancelling...")
                  : (UpdateManager.updating ? qsTr("Cancel All") : qsTr("Close"))
            enabled: !UpdateManager.cancelling
            flat: false
            implicitHeight: 34
            leftPadding: 14
            rightPadding: 14
            Keys.onReturnPressed: if (enabled) clicked()
            Keys.onEnterPressed: if (enabled) clicked()
            Keys.onRightPressed: nextItemInFocusChain(true).forceActiveFocus(Qt.TabFocus)
            Keys.onLeftPressed: nextItemInFocusChain(false).forceActiveFocus(Qt.TabFocus)
            background: Rectangle {
                radius: 6
                color: cancelOrCloseBtn.enabled
                       ? (cancelOrCloseBtn.down ? dialog.borderColor : (cancelOrCloseBtn.hovered ? dialog.bgCard : "transparent"))
                       : (dialog.isDarkTheme ? "#252932" : "#f3f4f6")
                border.width: cancelOrCloseBtn.visualFocus ? 2 : 1
                border.color: cancelOrCloseBtn.visualFocus ? dialog.accentColor : dialog.borderColor
            }
            contentItem: Label {
                text: cancelOrCloseBtn.text
                textFormat: Text.PlainText
                font: cancelOrCloseBtn.font
                color: cancelOrCloseBtn.enabled ? dialog.textPrimary : dialog.textMuted
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
            onClicked: {
                if (UpdateManager.updating) {
                    UpdateManager.cancelUpdate()
                } else {
                    dialog.close()
                }
            }
        }

        Button {
            id: updateAllBtn
            highlighted: true
            flat: false
            font.bold: updateAllBtn.enabled
            implicitHeight: 34
            leftPadding: 16
            rightPadding: 16
            text: UpdateManager.updating
                  ? qsTr("Updating...")
                  : (dialog.selectedTargetsHaveUpdate() ? qsTr("Update All") : qsTr("Rebuild & Deploy"))
            enabled: !UpdateManager.checking &&
                     !UpdateManager.updating &&
                     !UpdateManager.savingHost &&
                     UpdateManager.installerAvailable &&
                     (dialog.selectedHostKeysList().length > 0 || (dialog.isMacOs && includeClientBox.checked))
            Keys.onReturnPressed: if (enabled) clicked()
            Keys.onEnterPressed: if (enabled) clicked()
            Keys.onRightPressed: nextItemInFocusChain(true).forceActiveFocus(Qt.TabFocus)
            Keys.onLeftPressed: nextItemInFocusChain(false).forceActiveFocus(Qt.TabFocus)
            background: Rectangle {
                radius: 6
                color: updateAllBtn.enabled
                       ? (updateAllBtn.down
                          ? Qt.darker(dialog.accentColor, 1.15)
                          : (updateAllBtn.hovered ? Qt.lighter(dialog.accentColor, 1.08) : dialog.accentColor))
                       : (dialog.isDarkTheme ? "#252932" : "#e5e7eb")
                border.width: updateAllBtn.visualFocus ? 2 : (updateAllBtn.enabled ? 0 : 1)
                border.color: updateAllBtn.visualFocus
                              ? (updateAllBtn.enabled ? dialog.textPrimary : dialog.accentColor)
                              : dialog.borderColor
            }
            contentItem: Label {
                text: updateAllBtn.text
                textFormat: Text.PlainText
                font: updateAllBtn.font
                color: updateAllBtn.enabled ? (dialog.isDarkTheme ? "#0d1117" : "#ffffff") : dialog.textMuted
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
            onClicked: {
                dialog.editingHostKey = ""
                dialog.editingSshDraft = ""
                var selectedHosts = dialog.selectedHostKeysList()
                var forceRebuild = !dialog.selectedTargetsHaveUpdate()
                UpdateManager.startUpdate(selectedHosts.length > 0,
                                          dialog.isMacOs && includeClientBox.checked,
                                          selectedHosts,
                                          runHostTestsBox.checked,
                                          forceRebuild)
            }
        }
    }
}
