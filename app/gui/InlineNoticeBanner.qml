import QtQuick 2.9
import QtQuick.Controls 2.5
import QtQuick.Controls.Material 2.2
import QtQuick.Layouts 1.3

Rectangle {
    id: banner

    property string text: ""
    property string severity: "info" // "info" | "warning" | "muted"
    property string actionText: ""
    property string secondaryActionText: ""

    signal actionTriggered()
    signal secondaryActionTriggered()

    readonly property bool isWarning: severity === "warning"
    readonly property bool isMuted: severity === "muted"
    readonly property color accentColor: {
        if (typeof window !== "undefined" && window.theme) {
            if (isWarning) return window.theme.warningText
            if (isMuted) return window.theme.textSecondary
            return window.theme.infoText
        }
        return isWarning ? "#9a6700" : (isMuted ? "#59636e" : "#0550ae")
    }
    readonly property color bgTint: {
        if (typeof window !== "undefined" && window.theme && window.theme.isDark) {
            if (isWarning) return "#2d2416"
            if (isMuted) return "#1f2329"
            return "#172536"
        }
        if (isWarning) return "#fff8e6"
        if (isMuted) return "#f6f8fa"
        return "#eef6ff"
    }
    readonly property color borderTint: {
        if (typeof window !== "undefined" && window.theme && window.theme.isDark) {
            if (isWarning) return "#5c4318"
            if (isMuted) return "#343b46"
            return "#2b4b72"
        }
        if (isWarning) return "#e5c171"
        if (isMuted) return "#d0d7de"
        return "#b6d4fe"
    }

    implicitHeight: contentColumn.implicitHeight + 14
    radius: 6
    color: bgTint
    border.width: 1
    border.color: borderTint

    Rectangle {
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        width: 3
        radius: 2
        color: banner.accentColor
    }

    ColumnLayout {
        id: contentColumn
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        anchors.leftMargin: 11
        anchors.rightMargin: 10
        spacing: 6

        Label {
            Layout.fillWidth: true
            textFormat: Text.PlainText
            text: banner.text
            color: banner.accentColor
            font.pointSize: 10
            wrapMode: Text.WordWrap
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            visible: banner.actionText.length > 0 || banner.secondaryActionText.length > 0

            Button {
                id: actionButton
                visible: banner.actionText.length > 0
                text: banner.actionText
                font.pointSize: 10
                implicitHeight: 28
                topPadding: 3
                bottomPadding: 3
                leftPadding: 10
                rightPadding: 10
                // The banner shows any text it is given as plain text, never as markup
                contentItem: Label {
                    text: actionButton.text
                    textFormat: Text.PlainText
                    font: actionButton.font
                    color: actionButton.enabled ? actionButton.Material.foreground : actionButton.Material.hintTextColor
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    elide: Text.ElideRight
                }
                onClicked: banner.actionTriggered()
            }

            Button {
                id: secondaryActionButton
                visible: banner.secondaryActionText.length > 0
                text: banner.secondaryActionText
                font.pointSize: 10
                implicitHeight: 28
                topPadding: 3
                bottomPadding: 3
                leftPadding: 10
                rightPadding: 10
                // The banner shows any text it is given as plain text, never as markup
                contentItem: Label {
                    text: secondaryActionButton.text
                    textFormat: Text.PlainText
                    font: secondaryActionButton.font
                    color: secondaryActionButton.enabled ? secondaryActionButton.Material.foreground : secondaryActionButton.Material.hintTextColor
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    elide: Text.ElideRight
                }
                onClicked: banner.secondaryActionTriggered()
            }

            Item {
                Layout.fillWidth: true
            }
        }
    }
}
