// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
import QtQuick
import QtQuick.Controls

// Display's 3D setup: the runtime (TensorRT on NVIDIA cards, OpenVINO on Intel's, ONNX Runtime on any), the graphics
// card the model runs on, and the depth model, downloaded from
// its makers' release; with what to know first, the cautions in amber. Once both are there, a window's menu offers 3D.
Sheet {
    id: sheet
    width: 1150
    title: "3D setup"
    message: "A depth model estimates how far each part of a window's 2D video is, and each eye gets its own picture. Real 3D films (side by side, top and bottom) are shown as they are."
    readonly property color amber: app.dark ? "#ffcc4d" : "#7a4f00"
    onAboutToShow: video3dSetup.refresh()
    // What is still needed, kept above the list (the models are at its end, out of view until scrolled to).
    Rectangle {
        id: needsNote
        visible: video3dSetup.needs.length > 0
        width: parent.width - 20
        height: visible ? needsText.height + 26 : 0
        radius: 14
        color: Qt.rgba(1, 0.72, 0.1, app.dark ? 0.16 : 0.2)
        border.color: Qt.rgba(1, 0.72, 0.1, 0.65)
        border.width: 2
        Text {
            id: needsText
            x: 18
            y: 13
            width: parent.width - 36
            textFormat: Text.StyledText
            text: "<b>" + video3dSetup.needs + ".</b> " + video3dSetup.needsHow
            color: sheet.amber
            font.pixelSize: 22
            wrapMode: Text.WordWrap
        }
    }
    Flickable {
        width: parent.width
        // What the window leaves after the title, the text, what is still needed and Done (the window is 820 high).
        height: Math.min(contentHeight, Math.max(300, (sheet.parent ? sheet.parent.height : 820) - 330 - (needsNote.visible ? needsNote.height + 20 : 0)))
        contentHeight: inner.height
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar {
            policy: parent.contentHeight > parent.height ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff // more below: shown
        }
        Column {
            id: inner
            width: parent.width - 20
            spacing: 18
            // What to know first: cautions in amber, the rest as notes.
            Repeater {
                model: video3dSetup.notices
                delegate: Rectangle {
                    required property var modelData
                    readonly property bool caution: modelData.level === "warning"
                    width: inner.width
                    height: noteText.height + 26
                    radius: 14
                    color: caution ? Qt.rgba(1, 0.72, 0.1, app.dark ? 0.16 : 0.2) : app.selected
                    border.color: caution ? Qt.rgba(1, 0.72, 0.1, 0.65) : "transparent"
                    border.width: 2
                    Text {
                        id: noteText
                        x: 18
                        y: 13
                        width: parent.width - 36
                        textFormat: Text.StyledText
                        text: (caution ? "<b>Caution</b> " : "") + modelData.text
                        color: caution ? sheet.amber : app.subtext
                        font.pixelSize: 22
                        wrapMode: Text.WordWrap
                    }
                }
            }
            // How deep a 2D video is made: the parallax between its nearest and farthest things (Video3d::depthStrength).
            Card {
                width: inner.width
                heading: "Depth"
                SettingRow {
                    id: depthRow
                    readonly property string chosen: riftSettings.video3d.depth === "low" || riftSettings.video3d.depth === "high"
                        ? riftSettings.video3d.depth : "moderate"
                    label: "How deep 2D video looks"
                    detail: chosen === "low" ? "Low: gentle, easy on the eyes for long films."
                        : chosen === "high" ? "High: strong, things stand well out of the screen; edges show more."
                        : "Moderate: the default."
                    Row {
                        spacing: 10
                        anchors.verticalCenter: parent.verticalCenter
                        Repeater {
                            model: [{ id: "low", name: "Low" }, { id: "moderate", name: "Moderate" }, { id: "high", name: "High" }]
                            delegate: PillButton {
                                required property var modelData
                                text: modelData.name
                                primary: depthRow.chosen === modelData.id
                                onClicked: riftSettings.setVideo3dOption("depth", modelData.id)
                            }
                        }
                    }
                }
                SettingRow {
                    id: lookRow
                    readonly property bool rounder: riftSettings.video3d.look === "rounder"
                    label: "Look"
                    detail: rounder ? "Rounder: people and things have more volume, crisper outlines, the picture's edges stay still."
                        : "Classic: the depth as the model sees it."
                    separator: false
                    Row {
                        spacing: 10
                        anchors.verticalCenter: parent.verticalCenter
                        PillButton {
                            text: "Classic"
                            primary: !lookRow.rounder
                            onClicked: riftSettings.setVideo3dOption("look", "classic")
                        }
                        PillButton {
                            text: "Rounder"
                            primary: lookRow.rounder
                            onClicked: riftSettings.setVideo3dOption("look", "rounder")
                        }
                    }
                }
            }
            Card {
                width: inner.width
                heading: "Runtime"
                Repeater {
                    model: video3dSetup.runtimes
                    delegate: SettingRow {
                        id: runtimeRow
                        required property var modelData
                        required property int index
                        readonly property bool inUse: video3dSetup.runtimeInUse === modelData.id
                        label: modelData.name
                        labelColor: modelData.available ? app.text : app.subtext
                        detail: modelData.detail
                        detailColor: modelData.caution ? sheet.amber : app.subtext
                        separator: index < video3dSetup.runtimes.length - 1
                        PillButton {
                            anchors.verticalCenter: parent.verticalCenter
                            text: runtimeRow.inUse ? "In use" : "Use"
                            primary: runtimeRow.inUse
                            enabled_: runtimeRow.modelData.available
                            onClicked: video3dSetup.setRuntime(runtimeRow.modelData.id)
                        }
                    }
                }
            }
            Card {
                width: inner.width
                heading: "Graphics card"
                Repeater {
                    model: video3dSetup.cards
                    delegate: SettingRow {
                        id: cardRow
                        required property var modelData
                        required property int index
                        readonly property bool inUse: (riftSettings.video3d.device || "headset") === modelData.id
                        label: modelData.name
                        labelColor: modelData.available ? app.text : app.subtext
                        detail: modelData.detail
                        detailColor: modelData.caution ? sheet.amber : app.subtext
                        separator: index < video3dSetup.cards.length - 1
                        PillButton {
                            anchors.verticalCenter: parent.verticalCenter
                            text: cardRow.inUse ? "In use" : "Use"
                            primary: cardRow.inUse
                            enabled_: cardRow.modelData.available
                            onClicked: video3dSetup.setCard(cardRow.modelData.id)
                        }
                    }
                }
            }
            Card {
                width: inner.width
                heading: "Model"
                Repeater {
                    model: video3dSetup.models
                    delegate: SettingRow {
                        id: modelRow
                        required property var modelData
                        required property int index
                        readonly property bool inUse: riftSettings.video3d.model === modelData.id
                        label: modelData.name
                        detail: modelData.note + "\n" + Math.round(modelData.bytes / 1e6) + " MB, " + modelData.license + ", from " + modelData.source
                            + (modelData.downloading ? "\nDownloading: " + Math.round(modelData.progress * 100) + " %" : "")
                            + (modelData.error.length > 0 ? "\n" + modelData.error : "")
                        separator: index < video3dSetup.models.length - 1
                        Row {
                            spacing: 10
                            anchors.verticalCenter: parent.verticalCenter
                            PillButton {
                                visible: !modelRow.modelData.downloaded && !modelRow.modelData.downloading
                                text: "Download"
                                onClicked: video3dSetup.download(modelRow.modelData.id)
                            }
                            PillButton {
                                visible: modelRow.modelData.downloading
                                text: "Cancel"
                                onClicked: video3dSetup.cancel(modelRow.modelData.id)
                            }
                            PillButton {
                                visible: modelRow.modelData.downloaded
                                text: modelRow.inUse ? "In use" : "Use"
                                primary: modelRow.inUse
                                onClicked: video3dSetup.useModel(modelRow.modelData.id)
                            }
                            PillButton {
                                visible: modelRow.modelData.downloaded
                                text: "Delete"
                                destructive: true
                                onClicked: video3dSetup.remove(modelRow.modelData.id)
                            }
                        }
                    }
                }
            }
        }
    }
    PillButton {
        anchors.right: parent.right
        text: "Done"
        primary: true
        onClicked: sheet.close()
    }
}
