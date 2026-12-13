pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import "../Controls2"
import "../Controls2/TextTypes"

SheetType {
    id: root
    expandedHeight: Math.min(480, root.windowHeight - 80)

    Timer {
        interval: 5000
        repeat: true
        running: root.opened
        onTriggered: PntController.refreshServerLoads()
    }

    ColumnLayout {
        width: parent.width
        spacing: 12

        H2TextType {
            Layout.fillWidth: true
            Layout.margins: 16
            text: qsTr("Выберите конечный сервер")
        }

        ListView {
            Layout.fillWidth: true
            Layout.preferredHeight: Math.max(100, root.expandedHeight - 130)
            clip: true
            model: PntController.servers
            delegate: ListItemType {
                id: serverRow
                required property var modelData
                readonly property int loadPercent: modelData.loadPercent ?? -1
                readonly property string loadLabel: qsTr("Нагрузка %1").arg(loadPercent >= 0 ? qsTr("%1%").arg(loadPercent) : "—")
                width: ListView.view.width
                text: modelData.name
                subtitle: (modelData.ip || "—") + " · "
                          + (modelData.pingMs >= 0 ? qsTr("%1 ms").arg(modelData.pingMs) : "—")
                Accessible.description: subtitle + " · " + loadLabel

                StatusBadgeType {
                    text: serverRow.loadLabel
                    variant: {
                        if (serverRow.loadPercent < 0) return StatusBadgeType.Neutral
                        if (serverRow.loadPercent >= 85) return StatusBadgeType.Destructive
                        if (serverRow.loadPercent >= 65) return StatusBadgeType.Warning
                        return StatusBadgeType.Success
                    }
                }

                onClicked: {
                    root.close()
                    PntController.connectServer(modelData.id)
                }
            }
        }

        ButtonType {
            Layout.fillWidth: true
            Layout.leftMargin: 16
            Layout.rightMargin: 16
            text: qsTr("Отмена")
            variant: ButtonType.Text
            onClicked: root.close()
        }
    }
}
