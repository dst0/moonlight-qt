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

    readonly property int overlayAvailW: (Overlay.overlay && Overlay.overlay.width > 0)
                                         ? Overlay.overlay.width
                                         : (parent && parent.width > 0 ? parent.width : 1280)
    readonly property int overlayAvailH: (Overlay.overlay && Overlay.overlay.height > 0)
                                         ? Overlay.overlay.height
                                         : (parent && parent.height > 0 ? parent.height : 720)

    property bool showLogs: false
    property bool extraActiveStream: false
    property string editingHostKey: ""
    property string editingSshDraft: ""

    function selectedHostKeysList() {
        var keys = []
        var list = UpdateManager.hosts
        for (var i = 0; i < list.length; ++i) {
            var h = list[i]
            if (h.selected !== false) {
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

    function primaryKeyForHost(hostObj) {
        if (hostObj.uuid && hostObj.uuid.length > 0) return hostObj.uuid
        if (hostObj.hostIp && hostObj.hostIp.length > 0) return hostObj.hostIp
        return hostObj.name || ""
    }

    function deployStatusColor(status) {
        if (status === "updated" || status === "up_to_date" || status === "ok") return dialog.successColor
        if (status === "failed" || status === "rolled_back" || status === "error") return dialog.dangerColor
        if (status === "pending" || status === "queued") return dialog.warnColor
        return dialog.accentColor
    }

    function deployStatusBg(status) {
        if (status === "updated" || status === "up_to_date" || status === "ok") {
            return isDarkTheme ? "#192d22" : "#dafbe1"
        }
        if (status === "failed" || status === "rolled_back" || status === "error") {
            return isDarkTheme ? "#351b1e" : "#ffebe9"
        }
        if (status === "pending" || status === "queued") {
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
        if (status === "pending" || status === "queued") {
            return isDarkTheme ? "#6e5117" : "#d4a72c"
        }
        return isDarkTheme ? "#2f5785" : "#80ccff"
    }

    width: Math.min(820, Math.max(360, overlayAvailW - 40))
    height: Math.min(760, Math.max(320, overlayAvailH - 24))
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
        UpdateManager.checkForUpdates()
    }

    onClosed: {
        dialog.editingHostKey = ""
        dialog.editingSshDraft = ""
    }

    onShowLogsChanged: {
        if (showLogs) {
            logContainer.autoScrollLogs = true
            Qt.callLater(logContainer.scrollLogsToBottom)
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
                    visible: UpdateManager.targetSunshineCommitShort.length > 0
                    text: qsTr("Target origin/main: %1").arg(UpdateManager.targetSunshineCommitShort)
                    textFormat: Text.PlainText
                    font.pixelSize: 12
                    font.family: "Menlo"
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
        spacing: 8

        InlineNoticeBanner {
            Layout.fillWidth: true
            visible: UpdateManager.hasRunningStream || dialog.extraActiveStream
            severity: "warning"
            text: qsTr("Active stream detected. Updating a host restarts Sunshine on that host; updating Moonlight will stop open stream windows and relaunch.")
        }

        InlineNoticeBanner {
            Layout.fillWidth: true
            visible: UpdateManager.lastError.length > 0
            severity: "warning"
            text: UpdateManager.lastError
        }

        ScrollView {
            id: hostsScrollView
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: dialog.showLogs ? 165 : 220
            clip: true
            contentWidth: availableWidth
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
            ScrollBar.vertical.policy: hostsScrollView.needsVerticalScroll ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff

            readonly property bool needsVerticalScroll: hostsListColumn.implicitHeight > availableHeight + 1
            readonly property real scrollReserve: needsVerticalScroll ? 14 : 0

            ColumnLayout {
                id: hostsListColumn
                width: Math.max(200, hostsScrollView.availableWidth - hostsScrollView.scrollReserve)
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
                        readonly property bool editingSsh: dialog.editingHostKey.length > 0 && dialog.editingHostKey === hostKey
                        readonly property string hostDeployStatus: modelData.deployStatus || ""

                        Layout.fillWidth: true
                        implicitHeight: hostInner.implicitHeight + 14
                        radius: 8
                        color: dialog.bgCard
                        border.width: 1
                        border.color: dialog.borderColor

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
                                    checked: modelData.selected !== false
                                    enabled: !UpdateManager.updating
                                    padding: 0
                                    topPadding: 0
                                    bottomPadding: 0
                                    leftPadding: 0
                                    rightPadding: 0
                                    Layout.alignment: Qt.AlignVCenter
                                    onClicked: UpdateManager.setHostSelected(hostCard.hostKey, checked)
                                }

                                Label {
                                    text: modelData.name || modelData.hostIp
                                    textFormat: Text.PlainText
                                    font.bold: true
                                    font.pixelSize: 14
                                    color: dialog.textPrimary
                                    elide: Text.ElideRight
                                    Layout.maximumWidth: 220
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                Label {
                                    text: modelData.hostIp || ""
                                    textFormat: Text.PlainText
                                    font.pixelSize: 12
                                    font.family: "Menlo"
                                    color: dialog.textMuted
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                Label {
                                    text: modelData.online ? qsTr("Online") : (modelData.reachable ? qsTr("SSH Ready") : qsTr("Offline"))
                                    textFormat: Text.PlainText
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: modelData.online ? dialog.successColor : (modelData.reachable ? dialog.warnColor : dialog.dangerColor)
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

                                Rectangle {
                                    visible: hostCard.hostDeployStatus.length > 0
                                    radius: 4
                                    color: dialog.deployStatusBg(hostCard.hostDeployStatus)
                                    border.width: 1
                                    border.color: dialog.deployStatusBorder(hostCard.hostDeployStatus)
                                    implicitWidth: hostDeployStatusLabel.implicitWidth + 12
                                    implicitHeight: hostDeployStatusLabel.implicitHeight + 4
                                    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter

                                    Label {
                                        id: hostDeployStatusLabel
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
                                    text: qsTr("Current: %1 -> Target: %2")
                                          .arg((modelData.currentCommitShort && modelData.currentCommitShort.length > 0) ? modelData.currentCommitShort : qsTr("unknown"))
                                          .arg((modelData.targetCommitShort && modelData.targetCommitShort.length > 0)
                                               ? modelData.targetCommitShort
                                               : (UpdateManager.targetSunshineCommitShort || qsTr("checking")))
                                    textFormat: Text.PlainText
                                    font.pixelSize: 12
                                    font.family: "Menlo"
                                    color: dialog.textMuted
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 120
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                Label {
                                    text: modelData.updateAvailable === true
                                          ? qsTr("Update available")
                                          : (modelData.updateAvailable === false ? qsTr("Up to date") : qsTr("Checking..."))
                                    textFormat: Text.PlainText
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: modelData.updateAvailable === false
                                           ? dialog.successColor
                                           : (modelData.updateAvailable === true ? dialog.accentColor : dialog.textMuted)
                                    horizontalAlignment: Text.AlignRight
                                    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                Layout.leftMargin: hostInner.contentInset
                                spacing: 8

                                Label {
                                    visible: !hostCard.editingSsh
                                    text: qsTr("SSH: %1").arg((modelData.sshTarget && modelData.sshTarget.length > 0) ? modelData.sshTarget : qsTr("(auto-match failed)"))
                                    textFormat: Text.PlainText
                                    font.pixelSize: 12
                                    font.family: "Menlo"
                                    color: (modelData.sshTarget && modelData.sshTarget.length > 0) ? dialog.textMuted : dialog.dangerColor
                                    elide: Text.ElideRight
                                    Layout.maximumWidth: 260
                                    Layout.alignment: Qt.AlignVCenter
                                }

                                ToolButton {
                                    id: editSshBtn
                                    visible: !hostCard.editingSsh && !UpdateManager.updating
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
                                        color: dialog.accentColor
                                        horizontalAlignment: Text.AlignHCenter
                                        verticalAlignment: Text.AlignVCenter
                                    }
                                    onClicked: {
                                        dialog.editingSshDraft = modelData.sshTarget || ""
                                        dialog.editingHostKey = hostCard.hostKey
                                        sshInput.text = dialog.editingSshDraft
                                        sshInput.forceActiveFocus()
                                    }
                                }

                                TextField {
                                    id: sshInput
                                    visible: hostCard.editingSsh && !UpdateManager.updating
                                    Layout.preferredWidth: 190
                                    Layout.alignment: Qt.AlignVCenter
                                    placeholderText: qsTr("ssh-alias or user@host")
                                    font.pixelSize: 12
                                    Component.onCompleted: {
                                        if (hostCard.editingSsh) {
                                            text = dialog.editingSshDraft
                                            forceActiveFocus()
                                        }
                                    }
                                    onTextEdited: dialog.editingSshDraft = text
                                    Keys.onReturnPressed: saveSshBtn.clicked()
                                    Keys.onEnterPressed: saveSshBtn.clicked()
                                    Keys.onEscapePressed: function(event) {
                                        event.accepted = true
                                        cancelSshBtn.clicked()
                                    }
                                }

                                Button {
                                    id: saveSshBtn
                                    visible: hostCard.editingSsh && !UpdateManager.updating
                                    text: qsTr("Save")
                                    implicitHeight: 28
                                    topPadding: 2
                                    bottomPadding: 2
                                    Layout.alignment: Qt.AlignVCenter
                                    onClicked: {
                                        var draft = dialog.editingSshDraft
                                        dialog.editingHostKey = ""
                                        UpdateManager.saveHostSshTarget(modelData.uuid || "", modelData.hostIp || "", draft)
                                    }
                                }

                                Button {
                                    id: cancelSshBtn
                                    visible: hostCard.editingSsh && !UpdateManager.updating
                                    text: qsTr("Cancel")
                                    implicitHeight: 28
                                    topPadding: 2
                                    bottomPadding: 2
                                    Layout.alignment: Qt.AlignVCenter
                                    onClicked: {
                                        dialog.editingHostKey = ""
                                        dialog.editingSshDraft = ""
                                    }
                                }

                                Label {
                                    visible: (modelData.installDir && modelData.installDir.length > 0)
                                    text: modelData.installDir || ""
                                    textFormat: Text.PlainText
                                    font.pixelSize: 11
                                    font.family: "Menlo"
                                    color: dialog.textMuted
                                    elide: Text.ElideMiddle
                                    horizontalAlignment: Text.AlignRight
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 60
                                    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                                }

                                Item {
                                    visible: !(modelData.installDir && modelData.installDir.length > 0)
                                    Layout.fillWidth: true
                                }
                            }

                            Label {
                                visible: !!((modelData.deployMessage && modelData.deployMessage.length > 0) || (modelData.error && modelData.error.length > 0))
                                Layout.fillWidth: true
                                Layout.leftMargin: hostInner.contentInset
                                wrapMode: Text.Wrap
                                textFormat: Text.PlainText
                                font.pixelSize: 11
                                color: (modelData.error && modelData.error.length > 0 && (hostCard.hostDeployStatus === "failed" || hostCard.hostDeployStatus === "rolled_back" || hostCard.hostDeployStatus === ""))
                                       ? dialog.dangerColor
                                       : dialog.textMuted
                                text: (modelData.deployMessage && modelData.deployMessage.length > 0)
                                      ? modelData.deployMessage
                                      : (modelData.error || "")
                            }
                        }
                    }
                }

                Label {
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
                                checked: true
                                enabled: !UpdateManager.updating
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

                            Rectangle {
                                visible: clientCard.clientDeployStatus.length > 0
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
                                text: qsTr("Current: %1 -> Target: %2")
                                      .arg((UpdateManager.clientStatus.currentCommitShort && UpdateManager.clientStatus.currentCommitShort.length > 0)
                                           ? UpdateManager.clientStatus.currentCommitShort : qsTr("unknown"))
                                      .arg((UpdateManager.clientStatus.targetCommitShort && UpdateManager.clientStatus.targetCommitShort.length > 0)
                                           ? UpdateManager.clientStatus.targetCommitShort : (UpdateManager.targetClientCommitShort || qsTr("checking")))
                                textFormat: Text.PlainText
                                font.pixelSize: 12
                                font.family: "Menlo"
                                color: dialog.textMuted
                                elide: Text.ElideRight
                                Layout.fillWidth: true
                                Layout.minimumWidth: 120
                                Layout.alignment: Qt.AlignVCenter
                            }

                            Label {
                                text: UpdateManager.clientStatus.updateAvailable === true
                                      ? qsTr("Update available")
                                      : (UpdateManager.clientStatus.updateAvailable === false ? qsTr("Up to date") : qsTr("Checking..."))
                                textFormat: Text.PlainText
                                font.pixelSize: 11
                                font.bold: true
                                color: UpdateManager.clientStatus.updateAvailable === false
                                       ? dialog.successColor
                                       : (UpdateManager.clientStatus.updateAvailable === true ? dialog.accentColor : dialog.textMuted)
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
                            font.family: "Menlo"
                            color: dialog.textMuted
                            text: UpdateManager.clientStatus.installedPath || ""
                            textFormat: Text.PlainText
                        }

                        Label {
                            visible: !!((UpdateManager.clientStatus.deployMessage && UpdateManager.clientStatus.deployMessage.length > 0) ||
                                        (UpdateManager.clientStatus.error && UpdateManager.clientStatus.error.length > 0))
                            Layout.fillWidth: true
                            Layout.leftMargin: clientInner.contentInset
                            wrapMode: Text.Wrap
                            font.pixelSize: 11
                            color: (UpdateManager.clientStatus.error && UpdateManager.clientStatus.error.length > 0 &&
                                    (clientCard.clientDeployStatus === "failed" || clientCard.clientDeployStatus === "rolled_back" || clientCard.clientDeployStatus === ""))
                                   ? dialog.dangerColor
                                   : dialog.textMuted
                            text: (UpdateManager.clientStatus.deployMessage && UpdateManager.clientStatus.deployMessage.length > 0)
                                  ? UpdateManager.clientStatus.deployMessage
                                  : (UpdateManager.clientStatus.error || "")
                            textFormat: Text.PlainText
                        }
                    }
                }

                CheckBox {
                    id: runHostTestsBox
                    checked: false
                    enabled: !UpdateManager.updating
                    padding: 0
                    topPadding: 2
                    bottomPadding: 2
                    leftPadding: 0
                    rightPadding: 0
                    text: qsTr("Also run Sunshine host C++/Web UI tests before deploying (slower)")
                    font.pixelSize: 12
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

                readonly property var logFlickable: logScrollView.contentItem
                readonly property real logContentY: (logFlickable && logFlickable.contentY !== undefined)
                                                    ? logFlickable.contentY : 0
                readonly property real logContentH: (logFlickable && logFlickable.contentHeight !== undefined)
                                                    ? logFlickable.contentHeight : 0

                function scrollLogsToBottom() {
                    if (!dialog.showLogs || !logFlickable || logFlickable.contentHeight === undefined) {
                        return
                    }
                    var maxY = Math.max(0, Math.max(logFlickable.contentHeight, logTextArea.implicitHeight) - logFlickable.height)
                    programmaticScroll = true
                    if (logTextArea.selectedText.length === 0) {
                        logTextArea.cursorPosition = logTextArea.length
                    }
                    logFlickable.contentY = maxY
                    lastLogContentY = maxY
                    programmaticScroll = false
                }

                onLogContentHChanged: {
                    if (logFlickable && logContentH <= logFlickable.height + 1) {
                        autoScrollLogs = true
                    }
                    if (autoScrollLogs) {
                        Qt.callLater(scrollLogsToBottom)
                    }
                }

                onLogContentYChanged: {
                    if (!logFlickable || programmaticScroll) {
                        return
                    }
                    var maxY = Math.max(0, logContentH - logFlickable.height)
                    if (maxY <= 1 || logContentY >= maxY - 12) {
                        autoScrollLogs = true
                    } else if (logContentY < lastLogContentY - 1 || logFlickable.moving) {
                        autoScrollLogs = false
                    }
                    lastLogContentY = logContentY
                }

                ScrollView {
                    id: logScrollView
                    anchors.fill: parent
                    anchors.margins: 1
                    clip: true
                    contentWidth: availableWidth
                    ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                    ScrollBar.vertical.policy: (logContainer.logFlickable && logContainer.logContentH > logScrollView.height + 1)
                                               ? ScrollBar.AlwaysOn
                                               : ScrollBar.AlwaysOff

                    TextArea {
                        id: logTextArea
                        width: logScrollView.availableWidth
                        readOnly: true
                        selectByMouse: true
                        wrapMode: TextArea.Wrap
                        textFormat: TextEdit.PlainText
                        font.family: "Menlo"
                        font.pixelSize: 11
                        color: dialog.textPrimary
                        topPadding: 8
                        bottomPadding: 8
                        leftPadding: 10
                        rightPadding: 18
                        background: null
                        text: UpdateManager.logLines.join("\n")

                        onTextChanged: {
                            if (logContainer.autoScrollLogs) {
                                if (selectedText.length === 0) {
                                    cursorPosition = length
                                }
                                Qt.callLater(logContainer.scrollLogsToBottom)
                            }
                        }

                        onImplicitHeightChanged: {
                            if (logContainer.autoScrollLogs) {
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
            enabled: !UpdateManager.checking && !UpdateManager.updating
            flat: false
            implicitHeight: 34
            leftPadding: 14
            rightPadding: 14
            background: Rectangle {
                radius: 6
                color: refreshBtn.enabled
                       ? (refreshBtn.down ? dialog.borderColor : (refreshBtn.hovered ? dialog.bgCard : "transparent"))
                       : (dialog.isDarkTheme ? "#252932" : "#f3f4f6")
                border.width: 1
                border.color: dialog.borderColor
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
            text: UpdateManager.updating ? qsTr("Cancel") : qsTr("Close")
            flat: false
            implicitHeight: 34
            leftPadding: 14
            rightPadding: 14
            background: Rectangle {
                radius: 6
                color: cancelOrCloseBtn.down ? dialog.borderColor : (cancelOrCloseBtn.hovered ? dialog.bgCard : "transparent")
                border.width: 1
                border.color: dialog.borderColor
            }
            contentItem: Label {
                text: cancelOrCloseBtn.text
                textFormat: Text.PlainText
                font: cancelOrCloseBtn.font
                color: dialog.textPrimary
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
                  : (UpdateManager.updateAvailable ? qsTr("Update All") : qsTr("Rebuild & Deploy"))
            enabled: !UpdateManager.checking &&
                     !UpdateManager.updating &&
                     UpdateManager.installerAvailable &&
                     (dialog.selectedHostKeysList().length > 0 || includeClientBox.checked)
            background: Rectangle {
                radius: 6
                color: updateAllBtn.enabled
                       ? (updateAllBtn.down
                          ? Qt.darker(dialog.accentColor, 1.15)
                          : (updateAllBtn.hovered ? Qt.lighter(dialog.accentColor, 1.08) : dialog.accentColor))
                       : (dialog.isDarkTheme ? "#252932" : "#e5e7eb")
                border.width: updateAllBtn.enabled ? 0 : 1
                border.color: dialog.borderColor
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
                UpdateManager.startUpdate(selectedHosts.length > 0,
                                          includeClientBox.checked,
                                          selectedHosts,
                                          runHostTestsBox.checked)
            }
        }
    }
}
