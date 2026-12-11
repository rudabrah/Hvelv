import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Hvelv

// Noen andre har lagret (eller slettet) oppføringen mens du redigerte den. Ingenting
// overskrives uten at du velger det.
AppDialog {
    id: dialog
    objectName: "conflictDialog"

    title: info.deleted ? "Oppføringen er slettet" : "Oppføringen er endret av noen andre"
    modal: true
    width: 520
    closePolicy: Popup.CloseOnEscape

    property var info: ({})

    signal keepMine(var mine)
    signal useTheirs()

    function show(conflictInfo) {
        info = conflictInfo
        open()
    }

    function who() {
        const by = info.updatedBy || "Noen andre"
        const at = info.updatedAt ? " " + info.updatedAt.toLocaleString(Qt.locale("nb_NO"), "d. MMMM 'kl.' HH:mm") : ""
        return by + at
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 10

        Label {
            text: dialog.info.deleted
                  ? dialog.who() + " slettet «" + dialog.info.title + "» mens du redigerte den."
                  : dialog.who() + " lagret «" + dialog.info.title + "» mens du redigerte den."
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Label {
            visible: !dialog.info.deleted && (dialog.info.fields || []).length > 0
            text: "Forskjellig fra din versjon: " + (dialog.info.fields || []).join(", ")
            wrapMode: Text.WordWrap
            font.weight: Font.DemiBold
            Layout.fillWidth: true
        }
        Label {
            text: dialog.info.deleted
                  ? "Du kan lagre din versjon som en ny oppføring, eller forkaste endringene dine."
                  : "Velg hvilken versjon som skal gjelde. Lagrer du din, blir deres endringer overskrevet "
                    + "(et overskrevet passord havner i passordhistorikken). Usikker? Fortsett å redigere og "
                    + "sjekk med den som endret."
            wrapMode: Text.WordWrap
            color: palette.placeholderText
            font.pixelSize: 12
            Layout.fillWidth: true
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 6
            Button {
                objectName: "conflictContinue"
                text: "Fortsett å redigere"
                flat: true
                onClicked: dialog.close()
            }
            Item { Layout.fillWidth: true }
            Button {
                objectName: "conflictUseTheirs"
                text: dialog.info.deleted ? "Forkast mine" : "Bruk deres"
                onClicked: { dialog.close(); dialog.useTheirs() }
            }
            Button {
                objectName: "conflictKeepMine"
                text: dialog.info.deleted ? "Lagre som ny" : "Lagre min versjon"
                highlighted: true
                onClicked: { dialog.close(); dialog.keepMine(dialog.info.mine) }
            }
        }
    }
}
