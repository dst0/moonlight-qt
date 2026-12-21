import QtQuick 2.0
import QtQuick.Controls 2.2

import ComputerManager 1.0
import Session 1.0
import StreamSessionManager 1.0

Item {
    property string appName
    property var quitRunningAppFn
    property string stopSeparateWindowUuid : ""
    property bool quitDispatched : false
    property bool segueActive : false
    property Session nextSession : null
    property string nextAppName : ""
    property bool nextLaunchSeparateWindow : false
    property string nextComputerUuid : ""
    property string nextComputerName : ""

    property string stageText : qsTr("Quitting %1...").arg(appName)

    function dispatchQuitIfReady()
    {
        if (!segueActive || quitDispatched) {
            return
        }
        if (stopSeparateWindowUuid !== "" && StreamSessionManager.isComputerStreaming(stopSeparateWindowUuid)) {
            return
        }
        quitDispatched = true
        if (quitRunningAppFn) {
            quitRunningAppFn()
        }
    }

    function quitAppCompleted(error)
    {
        // Display a failed dialog if we got an error
        if (error !== undefined) {
            errorDialog.text = error
            errorDialog.open()
            console.error(error)
        }

        // If we're supposed to launch another game after this, do so now
        if (error === undefined && nextLaunchSeparateWindow) {
            StreamSessionManager.launchStream(nextComputerUuid, nextComputerName, nextAppName)
            stackView.pop()
        }
        else if (error === undefined && nextSession !== null) {
            var component = Qt.createComponent("StreamSegue.qml")
            var segue = component.createObject(stackView, {"appName": nextAppName, "session": nextSession})
            stackView.replace(segue)
        }
        else {
            // Exit this view
            stackView.pop()
        }
    }

    StackView.onActivated: {
        // Hide the toolbar before we start loading
        toolBar.visible = false
        segueActive = true
        quitDispatched = false

        // Connect the quit completion signal and wait for any local separate
        // stream window to exit before sending /cancel to the host.
        ComputerManager.quitAppCompleted.connect(quitAppCompleted)
        StreamSessionManager.activeStreamsChanged.connect(dispatchQuitIfReady)

        if (stopSeparateWindowUuid !== "" && StreamSessionManager.isComputerStreaming(stopSeparateWindowUuid)) {
            StreamSessionManager.stopStream(stopSeparateWindowUuid)
        }

        dispatchQuitIfReady()
    }

    StackView.onDeactivating: {
        segueActive = false

        // Show the toolbar again
        toolBar.visible = true

        // Disconnect signals
        ComputerManager.quitAppCompleted.disconnect(quitAppCompleted)
        StreamSessionManager.activeStreamsChanged.disconnect(dispatchQuitIfReady)
    }

    Row {
        anchors.centerIn: parent
        spacing: 5

        BusyIndicator {
            id: stageSpinner
            running: visible
        }

        Label {
            id: stageLabel
            height: stageSpinner.height
            textFormat: Text.PlainText
            text: stageText
            font.pointSize: 20
            verticalAlignment: Text.AlignVCenter

            wrapMode: Text.Wrap
        }
    }

    ErrorMessageDialog {
        id: errorDialog
    }
}
