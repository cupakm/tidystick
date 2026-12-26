// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "error.h"

#include <QTest>

#include <set>
#include <stdexcept>
#include <system_error>

using namespace tidystick;
using namespace Qt::StringLiterals;

namespace {

// What the program meets: a failure that the standard library reports with a technical text.
Error error_of(const std::exception_ptr& thrown) {
    try {
        std::rethrow_exception(thrown);
    } catch (...) {
        return error_of_current_exception();
    }
}

class ErrorTest : public QObject {
    Q_OBJECT

private slots:
    // A failure that has a sentence of its own is told by that sentence alone: no raw line of the standard library
    // goes to the terminal before it.
    void a_known_failure_logs_no_technical_line_data() {
        QTest::addColumn<int>("code");
        QTest::addColumn<ErrorKind>("kind");
        QTest::newRow("read-only") << static_cast<int>(std::errc::read_only_file_system) << ErrorKind::locked;
        QTest::newRow("no space") << static_cast<int>(std::errc::no_space_on_device) << ErrorKind::no_space_to_order;
        QTest::newRow("gone") << static_cast<int>(std::errc::no_such_device) << ErrorKind::drive_gone;
        QTest::newRow("no such device or address") << static_cast<int>(std::errc::no_such_device_or_address)
                                                   << ErrorKind::drive_gone;
        QTest::newRow("io") << static_cast<int>(std::errc::io_error) << ErrorKind::drive_failed;
        QTest::newRow("exists") << static_cast<int>(std::errc::file_exists) << ErrorKind::changed;
        QTest::newRow("no entry") << static_cast<int>(std::errc::no_such_file_or_directory) << ErrorKind::changed;
        QTest::newRow("not allowed") << static_cast<int>(std::errc::permission_denied) << ErrorKind::not_permitted;
        QTest::newRow("not permitted") << static_cast<int>(std::errc::operation_not_permitted)
                                      << ErrorKind::not_permitted;
    }

    void a_known_failure_logs_no_technical_line() {
        QFETCH(const int, code);
        QFETCH(const ErrorKind, kind);
        QTest::failOnWarning();
        const std::system_error failure(std::make_error_code(static_cast<std::errc>(code)), "filesystem error: cannot set");
        QCOMPARE(error_of(std::make_exception_ptr(failure)).kind, kind);
    }

    // A sentence that asks for a name has none to ask with here: such a failure counts as an unforeseen one, and the
    // text of the failure stays in the log.
    void a_failure_that_needs_a_name_is_logged() {
        QTest::ignoreMessage(QtWarningMsg, "too big: File too large");
        QCOMPARE(error_of(std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::file_too_large),
                                                                   "too big")))
                     .kind,
                 ErrorKind::stopped);
    }

    // One that has no sentence of its own is logged, as the sentence then says nothing of it.
    void an_unforeseen_failure_is_logged() {
        QTest::ignoreMessage(QtWarningMsg, "something odd");
        QCOMPARE(error_of(std::make_exception_ptr(std::runtime_error("something odd"))).kind, ErrorKind::stopped);
        QTest::ignoreMessage(QtWarningMsg, "an odd code: No data available");
        QCOMPARE(error_of(std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::no_message_available),
                                                                   "an odd code")))
                     .kind,
                 ErrorKind::stopped);
    }

    // Every kind is told by a sentence of its own, never by another kind's or the unforeseen one's, and one that
    // names a file or folder carries its name.
    void every_kind_has_a_sentence_of_its_own() {
        const std::set<ErrorKind> named{ErrorKind::starts_computer, ErrorKind::boot_file, ErrorKind::boot_file_on_the_way,
                                        ErrorKind::file_too_large,  ErrorKind::name_taken, ErrorKind::name_needed,
                                        ErrorKind::work_folder_name, ErrorKind::same_names, ErrorKind::order_not_set,
                                        ErrorKind::drive_inside,    ErrorKind::drive_inside_stays,
                                        ErrorKind::source_unreadable, ErrorKind::damaged_name,
                                        ErrorKind::damaged_folder,  ErrorKind::computer_folder};
        const std::string name = "BOOTX64.EFI";
        std::set<QString> sentences;
        for (int value = static_cast<int>(ErrorKind::unreadable); value <= static_cast<int>(ErrorKind::stopped); ++value) {
            const auto kind = static_cast<ErrorKind>(value);
            const QString sentence = message({kind, name});
            QVERIFY2(!sentence.contains(u"%1"_s), qPrintable(sentence));
            QCOMPARE(sentence.contains(QString::fromStdString(name)), named.contains(kind));
            QVERIFY2(sentences.insert(sentence).second, qPrintable(sentence));
        }
        // The top folder has no name: its own sentence, not one with a blank.
        const QString top = message({ErrorKind::order_not_set, {}});
        QVERIFY2(sentences.insert(top).second, qPrintable(top));
        QVERIFY(!top.contains(u"%1"_s) && !top.contains(u"  "_s));
    }
};

} // namespace

QTEST_GUILESS_MAIN(ErrorTest)
#include "error_test.moc"
