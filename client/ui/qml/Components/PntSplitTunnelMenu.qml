import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../Controls2"
import "../Controls2/TextTypes"

PageType {
    readonly property bool serverPolicyActive: PntController.splitPolicyMode.length > 0
    signal closeRequested()

    ColumnLayout {
        anchors.fill: parent
        spacing: 12

        NavigationBarType {
            Layout.fillWidth: true
            title: qsTr("Раздельное туннелирование")
            backButtonVisible: false
            ButtonType {
                text: qsTr("Закрыть")
                variant: ButtonType.Text
                onClicked: closeRequested()
            }
        }

        ListItemType {
            Layout.fillWidth: true
            text: qsTr("Сайты и IP-адреса")
            onClicked: stackView.push("qrc:/ui/qml/Pages2/PageSettingsSplitTunneling.qml",
                                      { editingFutureConnection: serverPolicyActive })
        }

        ListItemType {
            Layout.fillWidth: true
            text: qsTr("Приложения")
            onClicked: stackView.push("qrc:/ui/qml/Pages2/PageSettingsAppSplitTunneling.qml",
                                      { editingFutureConnection: serverPolicyActive })
        }

        BodyTextType {
            Layout.fillWidth: true
            Layout.margins: 16
            text: serverPolicyActive
                  ? qsTr("Правила заданы сервером. Личные правила сохранены и сейчас не применяются.")
                  : qsTr("Изменения применяются при следующем подключении.")
            wrapMode: Text.Wrap
        }
        BodyTextType {
            Layout.fillWidth: true
            Layout.leftMargin: 16
            Layout.rightMargin: 16
            visible: serverPolicyActive
            text: PntController.splitPolicyMode === "all-except"
                  ? qsTr("Всё через VPN, кроме списка")
                  : qsTr("Через VPN только список")
            wrapMode: Text.Wrap
        }
        ScrollView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: 16
            Layout.rightMargin: 16
            contentWidth: availableWidth
            BodyTextType {
                width: parent ? parent.width : 0
                text: PntController.splitPolicyTargets.join("\n")
                textFormat: Text.PlainText
                wrapMode: Text.WrapAnywhere
            }
        }
    }
}
