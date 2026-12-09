pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Hvelv

// Medlemmene i en felles database. Et nytt medlem godkjennes ved at databasenøkkelen pakkes inn
// til nøkkelen deres – men bare etter at dere har sammenlignet fingeravtrykket utenom Hvelv
// (Teams, telefon, ansikt til ansikt). Ellers kan noen med skrivetilgang til databasen legge
// inn sin egen nøkkel i et annet navn.
AppDialog {
    id: dialog
    objectName: "membersDialog"

    title: "Medlemmer – " + sourceName
    modal: true
    width: 600
    standardButtons: Dialog.Close

    property string sourceKey: ""
    property string sourceName: ""
    property var members: []
    property string confirmId: ""   // medlemmet som er i ferd med å godkjennes

    function openFor(key, name) {
        sourceKey = key
        sourceName = name
        confirmId = ""
        Vault.refreshMembers(key)
        reload()
        open()
    }
    function reload() { members = sourceKey === "" ? [] : Vault.members(sourceKey) }

    Connections {
        target: Vault
        function onSourcesChanged() { if (dialog.visible) dialog.reload() }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 8

        Label {
            text: "Godkjenn bare når fingeravtrykket under er nøyaktig det samme som det personen ser hos seg "
                  + "(under Databaser…). Sammenlign over Teams eller telefon – ikke i en e-post eller melding "
                  + "som kan være endret."
            wrapMode: Text.WordWrap
            color: palette.placeholderText
            font.pixelSize: 12
            Layout.fillWidth: true
        }

        Repeater {
            model: dialog.members
            delegate: Frame {
                id: row
                required property var modelData
                Layout.fillWidth: true

                ColumnLayout {
                    anchors.fill: parent
                    spacing: 2
                    RowLayout {
                        Layout.fillWidth: true
                        Label {
                            text: row.modelData.displayName + (row.modelData.isMe ? "  (deg)" : "")
                            font.weight: Font.DemiBold
                        }
                        Label {
                            text: row.modelData.login
                            color: palette.placeholderText
                            font.pixelSize: 12
                            Layout.fillWidth: true
                            elide: Text.ElideRight
                        }
                        Label {
                            text: row.modelData.approved ? "Godkjent" : "Venter"
                            color: row.modelData.approved ? "#107c10" : "#9d5d00"
                            font.pixelSize: 12
                        }
                    }
                    Label {
                        text: "Fingeravtrykk: " + row.modelData.fingerprint
                        font.family: "Consolas"
                        font.pixelSize: 13
                    }
                    Label {
                        visible: row.modelData.approved && row.modelData.approvedBy !== ""
                        text: "Godkjent av " + row.modelData.approvedBy
                        color: palette.placeholderText
                        font.pixelSize: 12
                    }
                    RowLayout {
                        visible: !row.modelData.approved
                        Layout.fillWidth: true
                        CheckBox {
                            id: compared
                            objectName: "comparedCheck"
                            text: "Jeg har sammenlignet fingeravtrykket med " + row.modelData.displayName
                            checked: false
                            Layout.fillWidth: true
                        }
                        Button {
                            objectName: "approveButton"
                            text: "Godkjenn"
                            highlighted: true
                            enabled: compared.checked && !Vault.busy
                            onClicked: Vault.approveMember(dialog.sourceKey, row.modelData.id, row.modelData.fingerprint)
                        }
                    }
                }
            }
        }

        Label {
            visible: dialog.members.length === 0
            text: "Ingen medlemmer funnet."
            color: palette.placeholderText
        }

        RowLayout {
            Layout.fillWidth: true
            Label {
                visible: Vault.errorMessage !== ""
                text: Vault.errorMessage
                color: "#c42b1c"
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Item { Layout.fillWidth: Vault.errorMessage === "" }
            Button {
                text: "Oppdater"
                onClicked: Vault.refreshMembers(dialog.sourceKey)
            }
        }
    }
}
