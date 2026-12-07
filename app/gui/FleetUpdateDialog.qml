import QtQuick 2.9
import QtQuick.Controls 2.5
import QtQuick.Controls.Material 2.2
import QtQuick.Layouts 1.3

import UpdateManager 1.0

NavigableDialog {
    id: dialog

    readonly property bool isDarkTheme: (typeof window !== "undefined" && window.theme && window.theme.isDark) ? true : false
    readonly property color bgCard: isDarkTheme ? "#252932" : "#f6f8fa"
    readonly property color borderColor: isDarkTheme ? "#343b46" : "#d0d7de"
    readonly property color textPrimary: isDarkTheme ? "#f0f6fc" : "#1f2328"
    readonly property color textMuted: isDarkTheme ? "#9ea7b3" : "#59636e"
    readonly property color successColor: isDarkTheme ? "#3fb950" : "#1a7f37"
    readonly property color accentColor: isDarkTheme ? "#58a6ff" : "#0969da"
    readonly property color dangerColor: isDarkTheme ? "#f85149" : "#cf222e"
    readonly property color warnColor: isDarkTheme ? "#d29922" : "#9a6700"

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

    width: Math.min(760, parent ? parent.width - 48 : 760)
    height: Math.min(680, parent ? parent.height - 48 : 680)
    padding: 18
    closePolicy: UpdateManager.updating ? Popup.NoAutoClose : (Popup.CloseOnEscape | Popup.CloseOnPressOutside)

    onOpened: {
        UpdateManager.checkForUpdates()
    }

    header: Item {
        implicitHeight: headerCol.implicitHeight + 16
        ColumnLayout {
            id: headerCol
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 18
            anchors.bottomMargin: 4
            spacing: 4

            RowLayout {
                Layout.fillWidth: true
                Label {
                    text: qsTr("Fleet Updates")
                    textFormat: Text.PlainText
                    font.pixelSize: 20
                    font.bold: true
                    color: dialog.textPrimary
                    Layout.fillWidth: true
                }
                Label {
                    visible: UpdateManager.targetSunshineCommitShort.length > 0
                    text: qsTr("Target origin/main: %1").arg(UpdateManager.targetSunshineCommitShort)
                    textFormat: Text.PlainText
                    font.pixelSize: 12
                    font.family: "Menlo"
                    color: dialog.accentColor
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
        spacing: 10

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
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true

            ColumnLayout {
                width: Math.max(200, dialog.availableWidth - 12)
                spacing: 8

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

                        Layout.fillWidth: true
                        implicitHeight: hostInner.implicitHeight + 20
                        radius: 8
                        color: dialog.bgCard
                        border.width: 1
                        border.color: dialog.borderColor

                        ColumnLayout {
                            id: hostInner
                            anchors.fill: parent
                            anchors.margins: 10
                            spacing: 6

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 8

                                CheckBox {
                                    checked: modelData.selected !== false
                                    enabled: !UpdateManager.updating
                                    padding: 0
                                    onClicked: UpdateManager.setHostSelected(hostCard.hostKey, checked)
                                }

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 1
                                    RowLayout {
                                        spacing: 8
                                        Label {
                                            text: modelData.name || modelData.hostIp
                                            textFormat: Text.PlainText
                                            font.bold: true
                                            font.pixelSize: 14
                                            color: dialog.textPrimary
                                        }
                                        Label {
                                            text: modelData.hostIp || ""
                                            textFormat: Text.PlainText
                                            font.pixelSize: 12
                                            font.family: "Menlo"
                                            color: dialog.textMuted
                                        }
                                        Label {
                                            text: modelData.online ? qsTr("Online") : (modelData.reachable ? qsTr("SSH Ready") : qsTr("Offline"))
                                            textFormat: Text.PlainText
                                            font.pixelSize: 11
                                            font.bold: true
                                            color: modelData.online ? dialog.successColor : (modelData.reachable ? dialog.warnColor : dialog.dangerColor)
                                        }
                                        Label {
                                            visible: modelData.streaming === true
                                            text: qsTr("Streaming")
                                            textFormat: Text.PlainText
                                            font.pixelSize: 11
                                            font.bold: true
                                            color: dialog.warnColor
                                        }
                                        Label {
                                            visible: modelData.pqTlsOk === true
                                            text: qsTr("PQ-TLS")
                                            textFormat: Text.PlainText
                                            font.pixelSize: 11
                                            font.bold: true
                                            color: dialog.accentColor
                                        }
                                    }

                                    RowLayout {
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
                                        }
                                    }
                                }

                                Label {
                                    visible: (modelData.deployStatus || "").length > 0
                                    text: (modelData.deployStatus || "").toUpperCase()
                                    textFormat: Text.PlainText
                                    font.pixelSize: 11
                                    font.bold: true
                                    color: {
                                        var st = modelData.deployStatus || ""
                                        if (st === "updated" || st === "up_to_date" || st === "ok") return dialog.successColor
                                        if (st === "failed" || st === "rolled_back" || st === "error") return dialog.dangerColor
                                        return dialog.accentColor
                                    }
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                Layout.leftMargin: 34
                                spacing: 8

                                Label {
                                    text: qsTr("SSH: %1").arg((modelData.sshTarget && modelData.sshTarget.length > 0) ? modelData.sshTarget : qsTr("(auto-match failed)"))
                                    textFormat: Text.PlainText
                                    font.pixelSize: 12
                                    font.family: "Menlo"
                                    color: (modelData.sshTarget && modelData.sshTarget.length > 0) ? dialog.textMuted : dialog.dangerColor
                                    visible: !hostCard.editingSsh
                                }

                                ToolButton {
                                    visible: !hostCard.editingSsh && !UpdateManager.updating
                                    text: qsTr("Edit SSH")
                                    font.pixelSize: 11
                                    padding: 4
                                    onClicked: {
                                        dialog.editingSshDraft = modelData.sshTarget || ""
                                        dialog.editingHostKey = hostCard.hostKey
                                    }
                                }

                                TextField {
                                    id: sshInput
                                    visible: hostCard.editingSsh
                                    Layout.preferredWidth: 200
                                    text: hostCard.editingSsh ? dialog.editingSshDraft : ""
                                    placeholderText: qsTr("ssh-alias or user@host")
                                    font.pixelSize: 12
                                    onTextEdited: dialog.editingSshDraft = text
                                }

                                Button {
                                    visible: hostCard.editingSsh
                                    text: qsTr("Save")
                                    onClicked: {
                                        var draft = dialog.editingSshDraft
                                        dialog.editingHostKey = ""
                                        UpdateManager.saveHostSshTarget(modelData.uuid || "", modelData.hostIp || "", draft)
                                    }
                                }

                                Button {
                                    visible: hostCard.editingSsh
                                    text: qsTr("Cancel")
                                    onClicked: {
                                        dialog.editingHostKey = ""
                                        dialog.editingSshDraft = ""
                                    }
                                }

                                Item { Layout.fillWidth: true }

                                Label {
                                    visible: (modelData.installDir && modelData.installDir.length > 0)
                                    text: modelData.installDir || ""
                                    textFormat: Text.PlainText
                                    font.pixelSize: 11
                                    font.family: "Menlo"
                                    color: dialog.textMuted
                                }
                            }

                            Label {
                                visible: (modelData.deployMessage && modelData.deployMessage.length > 0) || (modelData.error && modelData.error.length > 0)
                                Layout.fillWidth: true
                                Layout.leftMargin: 34
                                wrapMode: Text.Wrap
                                textFormat: Text.PlainText
                                font.pixelSize: 11
                                color: (modelData.error && modelData.error.length > 0 && (modelData.deployStatus === "failed" || modelData.deployStatus === "rolled_back" || modelData.deployStatus === ""))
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
                    Layout.topMargin: 6
                }

                Rectangle {
                    Layout.fillWidth: true
                    implicitHeight: clientInner.implicitHeight + 20
                    radius: 8
                    color: dialog.bgCard
                    border.width: 1
                    border.color: dialog.borderColor

                    ColumnLayout {
                        id: clientInner
                        anchors.fill: parent
                        anchors.margins: 10
                        spacing: 4

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 8

                            CheckBox {
                                id: includeClientBox
                                checked: true
                                enabled: !UpdateManager.updating
                                padding: 0
                            }

                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 1
                                RowLayout {
                                    spacing: 8
                                    Label {
                                        text: qsTr("Moonlight Secure Desktop.app")
                                        textFormat: Text.PlainText
                                        font.bold: true
                                        font.pixelSize: 14
                                        color: dialog.textPrimary
                                    }
                                    Label {
                                        visible: UpdateManager.clientStatus.clientDirty === true
                                        text: qsTr("Dirty dev build")
                                        textFormat: Text.PlainText
                                        font.pixelSize: 11
                                        font.bold: true
                                        color: dialog.warnColor
                                    }
                                }
                                RowLayout {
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
                                    }
                                }
                            }

                            Label {
                                visible: (UpdateManager.clientStatus.deployStatus || "").length > 0
                                text: (UpdateManager.clientStatus.deployStatus || "").toUpperCase()
                                textFormat: Text.PlainText
                                font.pixelSize: 11
                                font.bold: true
                                color: dialog.accentColor
                            }
                        }

                        Label {
                            visible: (UpdateManager.clientStatus.installedPath || "").length > 0
                            Layout.leftMargin: 34
                            font.pixelSize: 11
                            font.family: "Menlo"
                            color: dialog.textMuted
                            text: UpdateManager.clientStatus.installedPath || ""
                            textFormat: Text.PlainText
                        }

                        Label {
                            visible: (UpdateManager.clientStatus.deployMessage || "").length > 0
                            Layout.leftMargin: 34
                            font.pixelSize: 11
                            color: dialog.textMuted
                            text: UpdateManager.clientStatus.deployMessage || ""
                            textFormat: Text.PlainText
                        }
                    }
                }

                CheckBox {
                    id: runHostTestsBox
                    checked: false
                    enabled: !UpdateManager.updating
                    text: qsTr("Also run Sunshine host C++/Web UI tests before deploying (slower)")
                    font.pixelSize: 12
                }
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 4

            RowLayout {
                Layout.fillWidth: true
                Label {
                    text: UpdateManager.currentStage.length > 0 ? UpdateManager.currentStage : qsTr("Ready")
                    textFormat: Text.PlainText
                    font.pixelSize: 12
                    color: dialog.textPrimary
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
                ToolButton {
                    id: showLogsBtn
                    text: dialog.showLogs ? qsTr("Hide Log") : qsTr("Show Log (%1)").arg(UpdateManager.logLines.length)
                    font.pixelSize: 11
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

            ScrollView {
                Layout.fillWidth: true
                Layout.preferredHeight: dialog.showLogs ? 130 : 0
                visible: dialog.showLogs
                clip: true

                TextArea {
                    readOnly: true
                    selectByMouse: true
                    wrapMode: TextArea.Wrap
                    textFormat: TextEdit.PlainText
                    font.family: "Menlo"
                    font.pixelSize: 11
                    color: dialog.textPrimary
                    background: Rectangle {
                        color: dialog.bgCard
                        border.width: 1
                        border.color: dialog.borderColor
                        radius: 6
                    }
                    text: UpdateManager.logLines.join("\n")
                }
            }
        }
    }

    footer: DialogButtonBox {
        Button {
            text: qsTr("Refresh")
            enabled: !UpdateManager.checking && !UpdateManager.updating
            onClicked: UpdateManager.checkForUpdates()
        }

        Button {
            id: cancelOrCloseBtn
            text: UpdateManager.updating ? qsTr("Cancel") : qsTr("Close")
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
            text: UpdateManager.updating
                  ? qsTr("Updating...")
                  : (UpdateManager.updateAvailable ? qsTr("Update All") : qsTr("Rebuild & Deploy"))
            enabled: !UpdateManager.checking &&
                     !UpdateManager.updating &&
                     UpdateManager.installerAvailable &&
                     (dialog.selectedHostKeysList().length > 0 || includeClientBox.checked)
            contentItem: Label {
                text: updateAllBtn.text
                textFormat: Text.PlainText
                font: updateAllBtn.font
                color: updateAllBtn.enabled ? (dialog.isDarkTheme ? "#0d1117" : "#ffffff") : dialog.textMuted
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
            onClicked: {
                var selectedHosts = dialog.selectedHostKeysList()
                UpdateManager.startUpdate(selectedHosts.length > 0,
                                          includeClientBox.checked,
                                          selectedHosts,
                                          runHostTestsBox.checked)
            }
        }
    }
}
