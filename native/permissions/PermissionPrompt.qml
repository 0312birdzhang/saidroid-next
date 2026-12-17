import QtQuick 2.6
import Sailfish.Silica 1.0
import Sailfish.Lipstick 1.0

SystemDialog {
    id: dialog

    property int activeRequestId: 0
    property string promptTitle: requestApplication
    property string promptDescription: requestDescription
    property string promptIcon: requestIcon

    autoDismiss: true
    contentHeight: content.height

    function present(reqId, title, desc, icon) {
        activeRequestId = reqId
        promptTitle = title
        promptDescription = desc
        promptIcon = icon
        timeoutTimer.restart()
        dialog.activate()
        if (decision.daemonMode) {
            decision.reportShown(reqId)
        }
    }

    function complete(code) {
        if (activeRequestId <= 0) {
            return
        }
        var reqId = activeRequestId
        activeRequestId = 0
        timeoutTimer.stop()
        if (decision.daemonMode) {
            dialog.dismiss()
            decision.reportResult(reqId, code)
        } else {
            decision.finishResult(code)
        }
    }

    onDismissed: complete(5)

    Connections {
        target: decision
        onPromptRequested: dialog.present(requestId, title, description, icon)
        onPromptCanceled: {
            if (dialog.activeRequestId === requestId) {
                dialog.activeRequestId = 0
                timeoutTimer.stop()
                dialog.dismiss()
            }
        }
    }

    Component.onCompleted: {
        if (!decision.daemonMode) {
            dialog.present(1, requestApplication, requestDescription, requestIcon)
        }
    }

    Timer {
        id: timeoutTimer
        interval: 60000
        repeat: false
        onTriggered: dialog.complete(5)
    }

    Column {
        id: content

        width: parent.width
        topPadding: Math.max(Theme.paddingLarge * 3,
                             (dialog.orientation === Qt.PortraitOrientation
                              && Screen.topCutout && Screen.topCutout.height > 0)
                             ? Screen.topCutout.height + Theme.paddingSmall : 0)
        bottomPadding: Theme.paddingLarge

        Image {
            visible: dialog.promptIcon !== ""
            width: visible ? Theme.iconSizeExtraLarge : 0
            height: visible ? Theme.iconSizeExtraLarge : 0
            anchors.horizontalCenter: parent.horizontalCenter
            horizontalAlignment: Image.AlignHCenter
            verticalAlignment: Image.AlignVCenter
            fillMode: Image.PreserveAspectFit
            sourceSize.width: Theme.iconSizeExtraLarge
            sourceSize.height: Theme.iconSizeExtraLarge
            source: dialog.promptIcon
        }

        SystemDialogHeader {
            topPadding: 2 * Theme.paddingLarge
            title: dialog.promptTitle
            description: dialog.promptDescription
        }

        Column {
            width: parent.width

            SystemDialogTextButton {
                width: parent.width
                bottomPadding: topPadding
                text: "始终允许"
                onClicked: dialog.complete(0)
            }

            SystemDialogTextButton {
                width: parent.width
                bottomPadding: topPadding
                text: "仅本次允许"
                onClicked: dialog.complete(4)
            }

            SystemDialogTextButton {
                width: parent.width
                bottomPadding: topPadding
                text: "拒绝"
                onClicked: dialog.complete(1)
            }
        }
    }
}
