pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Hvelv

// Revisjonslogg for en felles database: hvem som åpnet, viste, kopierte, endret … og når.
// Hentingen av hemmeligheter logges av databasen selv; resten melder appen fra om.
AppDialog {
    id: dialog
    objectName: "auditLogDialog"

    title: "Revisjonslogg"
    modal: true
    // Kan åpnes fra en annen dialog: plasseres i hele vinduet.
    parent: Overlay.overlay
    anchors.centerIn: parent
    width: Math.min(860, parent ? parent.width - 60 : 860)
    height: Math.min(640, parent ? parent.height - 60 : 640)
    standardButtons: Dialog.Close

    property string sourceKey: ""
    property var rows: []
    property string filterText: ""
    readonly property var sharedSources: Vault.sources.filter(s => s.shared && s.open)
    readonly property var filtered: rows.filter(r => {
        const t = filterText.trim().toLowerCase()
        return t === "" || [r.who, r.login, r.action, r.title, r.detail].some(v => (v || "").toLowerCase().includes(t))
    })

    function openFor(key) {
        sourceKey = key || (sharedSources.length > 0 ? sharedSources[0].key : "")
        filterText = ""
        reload()
        open()
    }
    function reload() { rows = sourceKey === "" ? [] : Vault.auditLog(sourceKey, "", 1000) }

    readonly property var actionColors: ({
        "åpnet": "#2563eb", "vist": "#b45309", "kopiert": "#b45309", "autotype": "#b45309",
        "eksportert": "#c42b1c", "helsesjekk": "#c42b1c", "kopiert ut": "#c42b1c", "flyttet ut": "#c42b1c",
        "slettet": "#c42b1c", "godkjent": "#107c10"
    })

    ColumnLayout {
        anchors.fill: parent
        spacing: 8

        RowLayout {
            Layout.fillWidth: true
            ComboBox {
                visible: dialog.sharedSources.length > 1
                model: dialog.sharedSources
                textRole: "name"
                currentIndex: Math.max(0, dialog.sharedSources.findIndex(s => s.key === dialog.sourceKey))
                onActivated: (i) => { dialog.sourceKey = dialog.sharedSources[i].key; dialog.reload() }
            }
            TextField {
                placeholderText: "Filtrer på person, handling eller oppføring"
                Layout.fillWidth: true
                onTextChanged: dialog.filterText = text
            }
            Button { text: "Oppdater"; onClicked: dialog.reload() }
        }

        Label {
            text: dialog.sourceKey === "" ? "Ingen felles database er åpen."
                  : dialog.filtered.length + " av " + dialog.rows.length + " hendelser"
            color: palette.placeholderText
            font.pixelSize: 12
        }

        ListView {
            id: list
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: dialog.filtered
            ScrollBar.vertical: ScrollBar {}
            delegate: RowLayout {
                id: row
                required property var modelData
                width: ListView.view.width - 12
                spacing: 12
                Label {
                    text: Qt.formatDateTime(row.modelData.at, "dd.MM.yyyy HH:mm:ss")
                    font.family: "Consolas"
                    font.pixelSize: 12
                    color: palette.placeholderText
                    Layout.preferredWidth: 140
                }
                Label {
                    text: row.modelData.who
                    elide: Text.ElideRight
                    Layout.preferredWidth: 150
                    ToolTip.text: row.modelData.login
                    ToolTip.visible: whoHover.hovered && row.modelData.login !== ""
                    HoverHandler { id: whoHover }
                }
                Label {
                    text: row.modelData.action
                    font.weight: Font.DemiBold
                    color: dialog.actionColors[row.modelData.action] || palette.text
                    Layout.preferredWidth: 90
                }
                Label {
                    text: [row.modelData.title, row.modelData.detail].filter(s => s).join("  ·  ")
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
            }
        }
    }
}
