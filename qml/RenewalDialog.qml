pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Hvelv

// Oversikt etter avgang: oppføringene et tidligere medlem har brukt (ifølge revisjonsloggen).
// Til informasjon – om noe skal byttes, vurderes fra sak til sak. «Fornyet» kan merkes når det gjøres.
AppDialog {
    id: dialog
    objectName: "renewalDialog"

    title: "Brukt av " + memberName
    modal: true
    // Kan åpnes fra en annen dialog: plasseres i hele vinduet.
    parent: Overlay.overlay
    anchors.centerIn: parent
    width: Math.min(760, parent ? parent.width - 60 : 760)
    height: Math.min(620, parent ? parent.height - 60 : 620)
    standardButtons: Dialog.Close

    property string sourceKey: ""
    property string memberId: ""
    property string memberName: ""
    property var items: []

    function openFor(key, id, name) {
        sourceKey = key
        memberId = id
        memberName = name
        reload()
        open()
    }
    function reload() { items = memberId === "" ? [] : Vault.renewalList(sourceKey, memberId) }

    Connections {
        target: Vault
        function onShowEntryRequested(id) { dialog.close() }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 8

        Label {
            text: dialog.items.length === 0
                  ? dialog.memberName + " har ikke brukt noen oppføringer ifølge loggen."
                  : "Oppføringene " + dialog.memberName + " har brukt ifølge revisjonsloggen. Om noe skal byttes, "
                    + "vurderer dere selv – fornyelsesrutinen og kontaktpersonen står i oppføringen, og du kan "
                    + "merke det som er fornyet."
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }

        ListView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: 4
            model: dialog.items
            ScrollBar.vertical: ScrollBar {}
            delegate: Frame {
                id: row
                required property var modelData
                width: ListView.view.width - 12
                RowLayout {
                    anchors.fill: parent
                    spacing: 10
                    ColumnLayout {
                        spacing: 0
                        Layout.fillWidth: true
                        Label {
                            text: row.modelData.title
                            font.weight: Font.DemiBold
                            font.strikeout: row.modelData.renewed
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }
                        Label {
                            text: [row.modelData.customer, row.modelData.system].filter(s => s).join("  ·  ")
                            visible: text !== ""
                            color: palette.placeholderText
                            font.pixelSize: 12
                        }
                        Label {
                            text: "Sist brukt " + Qt.formatDateTime(row.modelData.lastAccess, "dd.MM.yyyy HH:mm")
                                  + " (" + row.modelData.actions + ")"
                                  + (row.modelData.viaBulk ? " – alt på en gang" : "")
                            color: palette.placeholderText
                            font.pixelSize: 12
                        }
                    }
                    Label {
                        visible: row.modelData.renewed
                        text: "Fornyet"
                        color: "#107c10"
                    }
                    Button {
                        text: "Vis"
                        onClicked: Vault.showEntry(row.modelData.entryId)
                    }
                    Button {
                        text: "Merk som fornyet"
                        visible: !row.modelData.renewed
                        flat: true
                        onClicked: {
                            if (Vault.markRenewed(dialog.sourceKey, row.modelData.entryId, dialog.memberId))
                                dialog.reload()
                        }
                    }
                }
            }
        }
    }
}
