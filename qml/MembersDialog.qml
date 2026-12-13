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
    property var removing: ({})     // medlemmet som er i ferd med å fjernes
    readonly property var active: members.filter(m => m.active)
    readonly property var former: members.filter(m => !m.active)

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
        function onShowEntryRequested(id) { dialog.close() }
        function onMemberRemoved(key, memberId, ok, message) {
            if (key !== dialog.sourceKey)
                return
            dialog.reload()
        }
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
            model: dialog.active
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
                        Button {
                            objectName: "removeMemberButton"
                            visible: !row.modelData.isMe
                            text: row.modelData.approved ? "Fjern…" : "Avvis…"
                            flat: true
                            enabled: !Vault.busy
                            onClicked: {
                                dialog.removing = row.modelData
                                confirmRemove.open()
                            }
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
            visible: dialog.active.length === 0
            text: "Ingen medlemmer funnet."
            color: palette.placeholderText
        }

        SectionHeader { text: "Tidligere medlemmer"; visible: dialog.former.length > 0 }
        Repeater {
            model: dialog.former
            delegate: RowLayout {
                id: formerRow
                required property var modelData
                Layout.fillWidth: true
                Label { text: formerRow.modelData.displayName; font.weight: Font.DemiBold }
                Label {
                    text: formerRow.modelData.login
                    color: palette.placeholderText
                    font.pixelSize: 12
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
                Button {
                    text: "Brukt av …"
                    onClicked: renewal.openFor(dialog.sourceKey, formerRow.modelData.id, formerRow.modelData.displayName)
                }
            }
        }

        RowLayout {
            visible: Vault.busy
            BusyIndicator { running: Vault.busy; implicitWidth: 24; implicitHeight: 24 }
            Label { text: "Bytter databasenøkkel og krypterer alt på nytt …"; color: palette.placeholderText }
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

    RenewalDialog { id: renewal }

    AppDialog {
        id: confirmRemove
        objectName: "confirmRemoveDialog"
        modal: true
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: 480
        title: dialog.removing.approved ? "Fjerne " + (dialog.removing.displayName || "") + "?"
                                        : "Avvise " + (dialog.removing.displayName || "") + "?"
        standardButtons: Dialog.Yes | Dialog.No
        Label {
            width: confirmRemove.availableWidth
            wrapMode: Text.WordWrap
            text: dialog.removing.approved
                  ? "Databasenøkkelen byttes, og alt krypteres på nytt, så " + (dialog.removing.displayName || "")
                    + " ikke kan lese noe som lagres etterpå. Under «Tidligere medlemmer» ser du hva "
                    + (dialog.removing.displayName || "") + " har brukt.\n\nHusk også å stenge påloggingen ("
                    + (dialog.removing.login || "") + ") til SQL Server."
                  : (dialog.removing.displayName || "") + " har ikke fått tilgang ennå og avvises uten nøkkelbytte."
        }
        onAccepted: Vault.removeMember(dialog.sourceKey, dialog.removing.id)
    }
}
