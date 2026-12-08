

/** \file
 * @brief member function of the UI_Constructor class
 *  displays the current band activity in the left pane of the UI
 */

#include "JS8_UI/mainwindow.h"

void UI_Constructor::displayBandActivity() {
    auto now = DriftingDateTime::currentDateTimeUtc();

    // Reset the header label text to accommodate minimal label setting
    int cols = ui->tableWidgetRXAll->columnCount();
    for (int c = 0; c < cols; ++c) {
        ui->tableWidgetRXAll->horizontalHeaderItem(c)->setText(
            columnLabel(m_origRxHeaderLabelMap[c]));
    }

    ui->tableWidgetRXAll->setFont(m_config.table_font());

    // View > New Band Activity line for each message: ticked, a frame the
    // sender marked first starts a new line at the same offset; unticked,
    // one line per offset. Display only: the frames kept per offset and
    // what a click, double-click or the menu does (the whole offset) are
    // the same either way.
    bool const splitLines =
        ui->actionBand_Activity_Line_Per_Message->isChecked();

    // Selected Offset, and the first frame time of the selected line
    int selectedOffset = -1;
    QDateTime selectedFirst;
    auto selectedItems = ui->tableWidgetRXAll->selectedItems();
    if (!selectedItems.isEmpty()) {
        selectedOffset = selectedItems.first()->data(Qt::UserRole).toInt();
        auto offsetItem =
            ui->tableWidgetRXAll->item(selectedItems.first()->row(), 0);
        if (offsetItem) {
            selectedFirst = offsetItem->data(Qt::UserRole + 1).toDateTime();
        }
    }

    ui->tableWidgetRXAll->setUpdatesEnabled(false);
    {
        // Scroll Position
        auto const currentScrollPos =
            ui->tableWidgetRXAll->verticalScrollBar()->value();

        // Clear the table
        ui->tableWidgetRXAll->setRowCount(0);

        // One table line: the texts of its shown frames, its last shown frame
        // (Age, SNR and the other columns), the frame the sort compares and
        // the time of its first shown frame.
        struct BandLine {
            int offset = 0;
            QStringList text;
            ActivityDetail last = {};
            ActivityDetail sortBy = {};
            QDateTime first;
            bool newest = false; // newest line at its offset
        };
        QList<BandLine> lines;

        // Build the lines, offsets in ascending order
        auto offsets = m_bandActivity.keys();
        std::stable_sort(offsets.begin(), offsets.end());

        foreach (int offset, offsets) {
            bool isOffsetSelected = (offset == selectedOffset);

            // Settings > Behavior "Frames displayed per band activity
            // offset:": only the latest that many frames at this offset are
            // shown; the older ones stay kept (up to 200).
            QList<ActivityDetail> items =
                m_bandActivity[offset].mid(qMax(0, int(m_bandActivity[offset].size()) -
                                                       m_config.band_frames_shown()));
            if (items.isEmpty()) {
                continue;
            }

            int activityAging = m_config.activity_aging();

            // hide items that shouldn't appear

            for (int i = 0; i < items.length(); i++) {
                auto item = items[i];

                bool shouldDisplay = true;

                // hide aged items
                if (!isOffsetSelected && activityAging &&
                    item.utcTimestamp.secsTo(now) / 60 >= activityAging) {
                    shouldDisplay = false;
                }

                // hide heartbeat items
                if (!ui->actionShow_Band_Heartbeats_and_ACKs->isChecked()) {
                    // hide heartbeats and acks if we have heartbeating
                    // hidden
                    if (item.text.contains(" @HB ") ||
                        item.text.contains(" HEARTBEAT ")) {
                        shouldDisplay = false;

                        // hide the previous item if this it shouldn't be
                        // displayed either...
                        if (i > 0 && items[i - 1].shouldDisplay &&
                            items[i - 1].text.endsWith(": ")) {
                            items[i - 1].shouldDisplay = false;
                        }
                    }

                    // if our previous item should not be displayed (or this
                    // is the first frame) and we have a MSG ID, then don't
                    // display it either.
                    if ((i == 0 || (i > 0 && !items[i - 1].shouldDisplay)) &&
                        (item.text.contains(" MSG ID "))) {
                        shouldDisplay = false;
                    }
                }

                // hide empty items
                if (item.text.isEmpty()) {
                    shouldDisplay = false;
                }

                // set the visibility of the item
                items[i].shouldDisplay = shouldDisplay;
            }

            // gather the items that should appear into lines
            int const firstLineIndex = lines.size();
            BandLine line;
            line.offset = offset;

            auto closeLine = [&]() {
                if (!line.text.isEmpty() &&
                    !Varicode::rstrip(line.text.join("")).isEmpty()) {
                    // One line per offset: the sort compares the offset's
                    // newest frame, as before this option.
                    line.sortBy = splitLines ? line.last : items.last();
                    lines.append(line);
                }
                line = BandLine();
                line.offset = offset;
            };

            foreach (ActivityDetail item, items) {
                if (!item.shouldDisplay) {
                    continue;
                }

                if (splitLines && (item.bits & Varicode::JS8CallFirst) ==
                                      Varicode::JS8CallFirst) {
                    closeLine();
                }

                if (item.isLowConfidence) {
                    item.text = QString("[%1]").arg(item.text);
                }

                if ((item.bits & Varicode::JS8CallLast) ==
                    Varicode::JS8CallLast) {
                    // append the eot character to the text
                    item.text = QString("%1 %2 ")
                                    .arg(Varicode::rstrip(item.text))
                                    .arg(m_config.eot());
                }
                if (line.text.isEmpty()) {
                    line.first = item.utcTimestamp;
                }
                line.text.append(item.text);
                line.last = item;
            }
            closeLine();

            if (lines.size() > firstLineIndex) {
                lines.last().newest = true;
            }
        }

        // Sort!
        auto const sort = getSortByReverse("bandActivity", "offset");

        // Time stamp comparison, easy stuff, just a total ordering on the
        // UTC time stamp field.

        auto const compareTimestamp = [](BandLine const &lhs,
                                         BandLine const &rhs) {
            return lhs.sortBy.utcTimestamp < rhs.sortBy.utcTimestamp;
        };

        // SNR comparison;  we always want insane SNR values to be at the end
        // of the list and the list is going to be reversed if reverse is set,
        // so we want to set things up so that insane elements are either all
        // at the beginning in the case of a reverse, or all at the end in the
        // standard case. Reverse takes care of itself; we just need to sort
        // out standard.

        auto const compareSNR = [reverse = sort.reverse](BandLine const &lhs,
                                                         BandLine const &rhs) {
            auto lhsSNR = lhs.sortBy.snr;
            auto rhsSNR = rhs.sortBy.snr;

            if (!reverse) {
                if (lhsSNR < -60 || lhsSNR > 60)
                    lhsSNR = -lhsSNR;
                if (rhsSNR < -60 || rhsSNR > 60)
                    rhsSNR = -rhsSNR;
            }

            return lhsSNR < rhsSNR;
        };

        // Submode comparison; slow mode isn't at the start of the enumeration;
        // it's in the middle of it. All the other modes are in the expected
        // order.

        auto const compareSubmode = [](BandLine const &lhs,
                                       BandLine const &rhs) {
            auto lhsSubmode = lhs.sortBy.submode;
            auto rhsSubmode = rhs.sortBy.submode;

            if (lhsSubmode == Varicode::JS8CallSlow)
                lhsSubmode = -lhsSubmode;
            if (rhsSubmode == Varicode::JS8CallSlow)
                rhsSubmode = -rhsSubmode;

            return lhsSubmode < rhsSubmode;
        };

        // The lines are already in offset order (lines at one offset oldest
        // first). If something other than offset was requested as the sort
        // by, perform an additional stable sort by the field requested.

        if (sort.by == "timestamp")
            std::stable_sort(lines.begin(), lines.end(), compareTimestamp);
        else if (sort.by == "snr")
            std::stable_sort(lines.begin(), lines.end(), compareSNR);
        else if (sort.by == "submode")
            std::stable_sort(lines.begin(), lines.end(), compareSubmode);

        // The sort comparators leave things in forward order. If a reverse sort
        // was requested, reverse the lines.

        if (sort.reverse)
            std::reverse(lines.begin(), lines.end());

        // The selected line: the one starting with the same frame; if it is
        // gone, the newest line at the selected offset.
        bool selectedLineFound = false;
        if (splitLines) {
            for (auto const &line : lines) {
                if (line.offset == selectedOffset &&
                    line.first == selectedFirst) {
                    selectedLineFound = true;
                    break;
                }
            }
        }

        // Build the table
        for (auto const &line : lines) {
            int const offset = line.offset;
            QStringList const &text = line.text;

            bool const isLineSelected =
                offset == selectedOffset &&
                (!splitLines || (selectedLineFound ? line.first == selectedFirst
                                                   : line.newest));

            int snr = line.last.snr;
            QString age = since(line.last.utcTimestamp);
            QDateTime timestamp = line.last.utcTimestamp;
            float tdrift = line.last.tdrift;
            int submode = line.last.submode;

            auto joined = Varicode::rstrip(text.join(""));

            ui->tableWidgetRXAll->insertRow(ui->tableWidgetRXAll->rowCount());
            int row = ui->tableWidgetRXAll->rowCount() - 1;
            int col = 0;

            auto offsetItem = new QTableWidgetItem(
                QString(columnLabel("%1 Hz")).arg(offset));
            offsetItem->setData(Qt::UserRole, QVariant(offset));
            offsetItem->setData(Qt::UserRole + 1, QVariant(line.first));
            offsetItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            ui->tableWidgetRXAll->setItem(row, col++, offsetItem);

            auto ageItem = new QTableWidgetItem(age);
            ageItem->setTextAlignment(Qt::AlignCenter);
            ageItem->setToolTip(timestamp.toString());
            ui->tableWidgetRXAll->setItem(row, col++, ageItem);

            auto snrText = Varicode::formatSNR(snr);
            auto snrItem = new QTableWidgetItem(
                snrText.isEmpty() ? ""
                                  : QString(columnLabel("%1 dB")).arg(snrText));
            snrItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            ui->tableWidgetRXAll->setItem(row, col++, snrItem);

            auto tdriftItem = new QTableWidgetItem(
                QString(columnLabel("%1 ms")).arg((int)(1000 * tdrift)));
            tdriftItem->setData(Qt::UserRole, QVariant(tdrift));
            tdriftItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            ui->tableWidgetRXAll->setItem(row, col++, tdriftItem);

            auto name = JS8::Submode::name(submode);
            auto submodeItem =
                (name == "JS8 40" || name == "JS8 60")
                    ? new QTableWidgetItem(name + " wpm")
                    : new QTableWidgetItem(name.left(1).replace("H", "N"));
            submodeItem->setToolTip((name == "JS8 40" || name == "JS8 60")
                                        ? name + " wpm"
                                        : name);
            submodeItem->setData(Qt::UserRole, QVariant(name));
            submodeItem->setTextAlignment(Qt::AlignCenter);
            ui->tableWidgetRXAll->setItem(row, col++, submodeItem);

            // Left-justified from the start of the message; a line too long
            // for the column is cut at its end (the table's textElideMode)
            // and shown whole in the tooltip.
            auto textItem = new QTableWidgetItem(joined);
            auto html = QString("<qt/>%1").arg(joined.toHtmlEscaped());
            html = html.replace(m_config.eot(), m_config.eot() + "<br/><br/>");
            html = html.replace(QRegularExpression("([<]br[/][>])+$"), "");
            textItem->setToolTip(html);
            textItem->setTextAlignment(Qt::AlignLeft | Qt::AlignVCenter);

            ui->tableWidgetRXAll->setItem(row, col++, textItem);

            if (isLineSelected) {
                for (int i = 0; i < ui->tableWidgetRXAll->columnCount(); i++) {
                    ui->tableWidgetRXAll->item(row, i)->setSelected(true);
                }
            }

            // A directed message in progress at this offset colours the
            // offset's newest line (the only line when unticked).
            bool isDirectedAllCall = false;
            if ((line.newest && isDirectedOffset(offset, &isDirectedAllCall) &&
                 !isDirectedAllCall) ||
                isMyCallIncluded(text.last())) {
                for (int i = 0; i < ui->tableWidgetRXAll->columnCount(); i++) {
                    ui->tableWidgetRXAll->item(row, i)->setBackground(
                        QBrush(m_config.color_MyCall()));
                }
            }

            if (!text.isEmpty()) {
                auto const list = joined.split(QRegularExpression("[:> ]"),
                                               Qt::SkipEmptyParts);
                QSet<QString> words(list.begin(), list.end());

                if (words.contains("CQ")) {
                    for (int i = 0; i < ui->tableWidgetRXAll->columnCount();
                         i++) {
                        ui->tableWidgetRXAll->item(row, i)->setBackground(
                            QBrush(m_config.color_CQ()));
                    }
                }

                auto matchingSecondaryWords =
                    m_config.secondary_highlight_words() & words;
                if (!matchingSecondaryWords.isEmpty()) {
                    for (int i = 0; i < ui->tableWidgetRXAll->columnCount();
                         i++) {
                        ui->tableWidgetRXAll->item(row, i)->setBackground(
                            QBrush(m_config.color_secondary_highlight()));
                    }
                }

                auto matchingPrimaryWords =
                    m_config.primary_highlight_words() & words;
                if (!matchingPrimaryWords.isEmpty()) {
                    for (int i = 0; i < ui->tableWidgetRXAll->columnCount();
                         i++) {
                        ui->tableWidgetRXAll->item(row, i)->setBackground(
                            QBrush(m_config.color_primary_highlight()));
                    }
                }
            }
        }

        // Set table color
        auto style = QString(
            "QTableWidget { background:%1; selection-background-color:%2; "
            "alternate-background-color:%1; color:%3; } "
            "QTableWidget::item:selected { background-color: %2; color: %3; }");
        style = style.arg(m_config.color_table_background().name());
        style = style.arg(m_config.color_table_highlight().name());
        style = style.arg(m_config.color_table_foreground().name());
        ui->tableWidgetRXAll->setStyleSheet(style);

        // Set the table palette for inactive selected row
        auto p = ui->tableWidgetRXAll->palette();

        p.setColor(QPalette::Highlight, m_config.color_table_highlight());
        p.setColor(QPalette::HighlightedText,
                   m_config.color_table_foreground());
        p.setColor(QPalette::Inactive, QPalette::Highlight,
                   p.color(QPalette::Active, QPalette::Highlight));
        ui->tableWidgetRXAll->setPalette(p);

        // Set item fonts
        for (int row = 0; row < ui->tableWidgetRXAll->rowCount(); row++) {
            for (int col = 0; col < ui->tableWidgetRXAll->columnCount();
                 col++) {
                auto item = ui->tableWidgetRXAll->item(row, col);
                if (item) {
                    item->setFont(m_config.table_font());
                }
            }
        }

        // Column labels
        ui->tableWidgetRXAll->horizontalHeader()->setVisible(
            showColumn("band", "labels"));

        // Hide columns
        ui->tableWidgetRXAll->setColumnHidden(0, !showColumn("band", "offset"));
        ui->tableWidgetRXAll->setColumnHidden(1,
                                              !showColumn("band", "timestamp"));
        ui->tableWidgetRXAll->setColumnHidden(2, !showColumn("band", "snr"));
        ui->tableWidgetRXAll->setColumnHidden(
            3, !showColumn("band", "tdrift", false));
        ui->tableWidgetRXAll->setColumnHidden(
            4, !showColumn("band", "submode", false));

        // Resize the table columns
        ui->tableWidgetRXAll->resizeColumnToContents(0);
        ui->tableWidgetRXAll->resizeColumnToContents(1);
        ui->tableWidgetRXAll->resizeColumnToContents(2);
        ui->tableWidgetRXAll->resizeColumnToContents(3);
        ui->tableWidgetRXAll->resizeColumnToContents(4);

        // Reset the scroll position
        ui->tableWidgetRXAll->verticalScrollBar()->setValue(currentScrollPos);
    }
    ui->tableWidgetRXAll->setUpdatesEnabled(true);
}
