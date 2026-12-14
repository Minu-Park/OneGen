// OneGen full device panel (playgroundPanelContract 2, #910 Phase 4d).
//
// Thin package composition over the Host-owned standard panel: the
// bridge-aware layout, models and intents live in the linked
// Playground.DevicePanel 1.0 module (DevicePanelAdapter +
// HierarchicalPanel); this file only binds the container's `devicePanel`
// bridge, the package fallback title and the package stream bar. The
// stream bar invokes the declared `onegen.*` actions with their rendered
// tokens through the bridge; the binding keeps its prompt path for every
// one of them. Prompts, faults, failures and active operations are Host
// safety-frame surfaces and are never rendered here.
import QtQuick
import QtQuick.Layouts
import Playground.DevicePanel 1.0
import Playground.UI 1.0 as Ui

Item {
    id: root
    objectName: "devicePanelRoot"
    readonly property int playgroundPanelContract: 2

    HierarchicalPanel {
        anchors.fill: parent
        bridge: devicePanel
        fallbackTitle: qsTr("GenICam")

        RowLayout {
            id: streamBar
            objectName: "onegenStreamBar"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.preferredHeight: 33
            spacing: Ui.Theme.metrics["SPACE_ROW"]
            visible: streamAction !== null || copyAction !== null
                     || restoreAction !== null

            property var streamAction: devicePanel && devicePanel.actions
                ? devicePanel.actions["onegen.stream-select"] : null
            property var copyAction: devicePanel && devicePanel.actions
                ? devicePanel.actions["onegen.copy-module-settings"] : null
            property var restoreAction: devicePanel && devicePanel.actions
                ? devicePanel.actions["onegen.restore-module-settings"] : null

            Ui.Label {
                Layout.alignment: Qt.AlignVCenter
                text: qsTr("Data stream")
                inkRole: "secondaryText"
                sizeRole: "caption"
                elide: Text.ElideRight
                maximumLineCount: 1
            }

            Item {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
            }

            Ui.GlyphButton {
                objectName: "onegenStreamSelect"
                Layout.alignment: Qt.AlignVCenter
                glyph: "camera"
                tooltip: qsTr("Select data stream")
                visible: streamBar.streamAction !== null
                enabled: streamBar.streamAction !== null
                    && streamBar.streamAction.enabled === true
                onClicked: {
                    if (streamBar.streamAction)
                        devicePanel.invokeAction("onegen.stream-select",
                                                 String(streamBar.streamAction.token));
                }
            }

            Ui.GlyphButton {
                objectName: "onegenCopyModuleSettings"
                Layout.alignment: Qt.AlignVCenter
                glyph: "copy"
                tooltip: qsTr("Copy module settings")
                visible: streamBar.copyAction !== null
                enabled: streamBar.copyAction !== null
                    && streamBar.copyAction.enabled === true
                onClicked: {
                    if (streamBar.copyAction)
                        devicePanel.invokeAction("onegen.copy-module-settings",
                                                 String(streamBar.copyAction.token));
                }
            }

            Ui.GlyphButton {
                objectName: "onegenRestoreModuleSettings"
                Layout.alignment: Qt.AlignVCenter
                glyph: "folder"
                tooltip: qsTr("Restore module settings")
                visible: streamBar.restoreAction !== null
                enabled: streamBar.restoreAction !== null
                    && streamBar.restoreAction.enabled === true
                onClicked: {
                    if (streamBar.restoreAction)
                        devicePanel.invokeAction("onegen.restore-module-settings",
                                                 String(streamBar.restoreAction.token));
                }
            }
        }
    }
}
