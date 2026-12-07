/** \file
 * @brief member functions of the UI_Constructor class
 *  save the screen (Band Activity, Call Activity and RX text of every band,
 *  and the outgoing message box) to activity-state.json while the program
 *  runs, and put it back at start-up, so a crash or power cut loses at most
 *  a few seconds of it.
 * @note JS8Call Plus
 */

#include "JS8_UI/mainwindow.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace {

QString const kScreenStateFile = QStringLiteral("activity-state.json");
int const kScreenStateVersion = 1;

QJsonValue timeToJson(QDateTime const &t) {
    return t.isValid() ? QJsonValue(double(t.toMSecsSinceEpoch()))
                       : QJsonValue();
}

// Saved times are moved forward by the time the program was not running, so
// rows come back with the age they had when it stopped.
QDateTime timeFromJson(QJsonValue const &v, qint64 shiftMs) {
    if (!v.isDouble()) {
        return QDateTime();
    }
    return QDateTime::fromMSecsSinceEpoch(qint64(v.toDouble()) + shiftMs,
                                          QTimeZone::utc());
}

} // namespace

QString UI_Constructor::screenStatePath() const {
    return m_config.writeable_data_dir().absoluteFilePath(kScreenStateFile);
}

void UI_Constructor::requestScreenStateSave() { m_screenStateUrgent = true; }

void UI_Constructor::saveScreenState() {
    m_screenStateUrgent = false;
    if (!m_screenStateReady) {
        return;
    }

    // Every band: the lists kept for bands we have left, and the lists on the
    // screen for the band we are on.
    auto bandActivity = m_bandActivityBandCache;
    auto callActivity = m_callActivityBandCache;
    auto rxText = m_rxTextBandCache;
    bandActivity[m_lastBand] = m_bandActivity;
    callActivity[m_lastBand] = m_callActivity;
    rxText[m_lastBand] = ui->textEditRX->toHtml();

    QStringList bandNames = bandActivity.keys() + callActivity.keys() +
                            rxText.keys();
    bandNames.removeDuplicates();

    QJsonObject bands;
    for (auto const &band : bandNames) {
        QJsonArray bandRows;
        auto const offsets = bandActivity.value(band);
        for (auto it = offsets.cbegin(); it != offsets.cend(); ++it) {
            for (auto const &d : it.value()) {
                bandRows.append(QJsonObject{
                    {"key", it.key()},
                    {"lowConfidence", d.isLowConfidence},
                    {"compound", d.isCompound},
                    {"directed", d.isDirected},
                    {"buffered", d.isBuffered},
                    {"bits", d.bits},
                    {"dial", d.dial},
                    {"offset", d.offset},
                    {"text", d.text},
                    {"time", timeToJson(d.utcTimestamp)},
                    {"snr", d.snr},
                    {"tdrift", double(d.tdrift)},
                    {"submode", d.submode},
                });
            }
        }

        QJsonArray callRows;
        auto const calls = callActivity.value(band);
        for (auto it = calls.cbegin(); it != calls.cend(); ++it) {
            auto const &c = it.value();
            callRows.append(QJsonObject{
                {"key", it.key()},
                {"call", c.call},
                {"through", c.through},
                {"grid", c.grid},
                {"dial", c.dial},
                {"offset", c.offset},
                {"cqTime", timeToJson(c.cqTimestamp)},
                {"ackTime", timeToJson(c.ackTimestamp)},
                {"time", timeToJson(c.utcTimestamp)},
                {"snr", c.snr},
                {"bits", c.bits},
                {"tdrift", double(c.tdrift)},
                {"submode", c.submode},
            });
        }

        bands[band] = QJsonObject{
            {"bandActivity", bandRows},
            {"callActivity", callRows},
            {"rxText", rxText.value(band)},
        };
    }

    QJsonObject mine{
        {"bands", bands},
        {"outgoingText", ui->extFreeTextMsgEdit->toPlainText()},
        // what the settings file holds; a change here also saves it
        {"dialFreq", double(m_lastMonitoredFrequency)},
        {"offset", freq()},
        {"submode", m_nSubMode},
        {"hb", ui->actionModeJS8HB->isChecked()},
        {"hbAck", ui->actionHeartbeatAcknowledgements->isChecked()},
        {"multiDecode", ui->actionModeMultiDecoder->isChecked()},
    };

    // Unchanged since the last save: nothing to write.
    auto const content = QJsonDocument(mine).toJson(QJsonDocument::Compact);
    if (content == m_screenStateLastContent) {
        return;
    }

    auto const config = m_multi_settings->configuration_name();
    QJsonObject root = m_screenStateOther;
    QJsonObject configs = root.value("configurations").toObject();
    mine["savedAt"] = timeToJson(DriftingDateTime::currentDateTimeUtc());
    configs[config] = mine;
    root["version"] = kScreenStateVersion;
    root["configurations"] = configs;

    // Written to a new file that then replaces the old one, so a crash part
    // way through leaves the previous save in place.
    QSaveFile file(screenStatePath());
    if (!file.open(QIODevice::WriteOnly) ||
        file.write(QJsonDocument(root).toJson(QJsonDocument::Compact)) < 0 ||
        !file.commit()) {
        qCWarning(mainwindow_js8)
            << "could not save" << screenStatePath() << file.errorString();
        return;
    }
    m_screenStateLastContent = content;

    // The dial, offset, speed and window layout live in the settings file.
    writeSettings();
    m_settings->sync();
}

void UI_Constructor::loadScreenState() {
    m_screenStateReady = true;

    QFile file(screenStatePath());
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    auto const doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) {
        qCWarning(mainwindow_js8) << "could not read" << screenStatePath();
        return;
    }

    auto const config = m_multi_settings->configuration_name();
    m_screenStateOther = doc.object();
    auto const mine = m_screenStateOther.value("configurations")
                          .toObject()
                          .value(config)
                          .toObject();
    if (mine.isEmpty() || m_config.reset_activity()) {
        return;
    }

    auto const savedAt = qint64(mine.value("savedAt").toDouble());
    auto const now = DriftingDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
    auto const shiftMs = savedAt > 0 && now > savedAt ? now - savedAt : 0;

    auto const bands = mine.value("bands").toObject();
    for (auto it = bands.constBegin(); it != bands.constEnd(); ++it) {
        auto const band = it.key();
        auto const saved = it.value().toObject();

        BandActivity bandActivity;
        for (auto const &v : saved.value("bandActivity").toArray()) {
            auto const o = v.toObject();
            ActivityDetail d = {};
            d.isLowConfidence = o.value("lowConfidence").toBool();
            d.isCompound = o.value("compound").toBool();
            d.isDirected = o.value("directed").toBool();
            d.isBuffered = o.value("buffered").toBool();
            d.bits = o.value("bits").toInt();
            d.dial = o.value("dial").toInt();
            d.offset = o.value("offset").toInt();
            d.text = o.value("text").toString();
            d.utcTimestamp = timeFromJson(o.value("time"), shiftMs);
            d.snr = o.value("snr").toInt();
            d.tdrift = float(o.value("tdrift").toDouble());
            d.submode = o.value("submode").toInt();
            bandActivity[o.value("key").toInt()].append(d);
        }

        QMap<QString, CallDetail> callActivity;
        for (auto const &v : saved.value("callActivity").toArray()) {
            auto const o = v.toObject();
            CallDetail c = {};
            c.call = o.value("call").toString();
            c.through = o.value("through").toString();
            c.grid = o.value("grid").toString();
            c.dial = o.value("dial").toInt();
            c.offset = o.value("offset").toInt();
            c.cqTimestamp = timeFromJson(o.value("cqTime"), shiftMs);
            c.ackTimestamp = timeFromJson(o.value("ackTime"), shiftMs);
            c.utcTimestamp = timeFromJson(o.value("time"), shiftMs);
            c.snr = o.value("snr").toInt();
            c.bits = o.value("bits").toInt();
            c.tdrift = float(o.value("tdrift").toDouble());
            c.submode = o.value("submode").toInt();
            callActivity[o.value("key").toString()] = c;
        }

        m_bandActivityBandCache[band] = bandActivity;
        m_callActivityBandCache[band] = callActivity;
        m_rxTextBandCache[band] = saved.value("rxText").toString();
    }

    // Until the radio reports its frequency the screen belongs to no band
    // (""), which is also where out-of-band activity is kept. The lists
    // loaded from the settings file are replaced: they hold every band mixed.
    m_bandActivity = m_bandActivityBandCache.value(m_lastBand);
    m_callActivity = m_callActivityBandCache.value(m_lastBand);
    ui->textEditRX->setHtml(m_rxTextBandCache.value(m_lastBand));
    QTimer::singleShot(0, this, [this]() {
        ui->textEditRX->verticalScrollBar()->setValue(
            ui->textEditRX->verticalScrollBar()->maximum());
    });

    // Shown now; updateCurrentBand() puts it back after the first band report,
    // whose clear empties the box.
    m_screenStateOutgoing = mine.value("outgoingText").toString();
    if (!m_screenStateOutgoing.isEmpty() &&
        ui->extFreeTextMsgEdit->toPlainText().isEmpty()) {
        ui->extFreeTextMsgEdit->setPlainText(m_screenStateOutgoing);
    }

    m_screenStateLoaded = true;
}
