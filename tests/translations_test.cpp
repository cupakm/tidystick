// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The languages: every text of the program translated, the language chosen by the settings POSIX and gettext define
// (the program run again under each setting), Qt's own buttons in that language, and the order of names by the
// collation setting.
#include "name_order.h"
#include "languages.h"
#include "translations.h"

#include "about_dialog.h"
#include "conversion_settings.h"
#include "info_dialog.h"
#include "fake_drives.h"
#include "main_window.h"
#include "prepare_dialog.h"
#include "rename_drive_dialog.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QGroupBox>
#include <QKeySequence>
#include <QLabel>
#include <QMenu>
#include <QMap>
#include <QMenuBar>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QShortcut>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTextBrowser>
#include <QTest>
#include <QTranslator>

#include <algorithm>
#include <array>
#include <set>
#include <span>

using namespace Qt::StringLiterals;
using namespace tidystick;

namespace {

constexpr auto probe_argument = "--probe";
constexpr int process_wait_milliseconds = 60'000;
constexpr int fewest_messages = 100;
constexpr int english_plural_forms = 2;
constexpr qint64 card_bytes = 32'000'000'000;

struct Language {
    QString code;
    int plural_forms;
};
QString sources_folder() {
    return QDir(QStringLiteral(TIDYSTICK_TESTS "/..")).canonicalPath();
}

// All but English, each with the plural forms Qt gives it; the_list_of_languages_is_met holds them to the list.
const std::array<Language, 2> translated_languages{Language{u"de"_s, 2}, Language{u"sk"_s, 3}};

QStringList translated_codes() {
    QStringList codes;
    for (const Language& language : translated_languages) {
        codes << language.code;
    }
    return codes;
}

// The languages of the program's texts, i18n/languages.txt, but English.
QStringList listed_but_english() {
    QStringList codes;
    for (const char* code : languages) {
        if (code != languages.front()) {
            codes << QString::fromLatin1(code);
        }
    }
    codes.sort();
    return codes;
}

// The languages a packaging file gives its texts in, by the name of the text: the group of `marked` is the name, the
// other the language's code.
QMap<QString, QStringList> languages_by_text(const QString& file, const QRegularExpression& marked) {
    QFile source(sources_folder() + u'/' + file);
    QMap<QString, QStringList> found;
    if (!source.open(QIODevice::ReadOnly)) {
        return found;
    }
    for (const QRegularExpressionMatch& match : marked.globalMatch(QString::fromUtf8(source.readAll()))) {
        QStringList& codes = found[match.captured(u"text"_s)];
        if (!codes.contains(match.captured(u"code"_s))) {
            codes << match.captured(u"code"_s);
            codes.sort();
        }
    }
    return found;
}

// The letters after "&" in the texts of one scope are all different; the clashes, one line each.
QStringList accelerator_clashes(const QStringList& texts, const QString& scope) {
    QMap<QString, QString> seen;
    QStringList clashes;
    for (const QString& text : texts) {
        const QKeySequence mnemonic = QKeySequence::mnemonic(text);
        if (mnemonic.isEmpty()) {
            continue;
        }
        const QString key = mnemonic.toString();
        if (seen.contains(key)) {
            clashes << u"%1: %2 for \"%3\" and \"%4\""_s.arg(scope, key, seen.value(key), text);
        }
        seen.insert(key, text);
    }
    return clashes;
}

class TranslationsTest : public QObject {
    Q_OBJECT

private slots:
    // What has to name each language of the list by itself, as its format asks for it.
    void the_list_of_languages_is_met() {
        const QStringList listed = listed_but_english();
        QStringList here = translated_codes();
        here.sort();
        QCOMPARE(here, listed);
        static const QRegularExpression desktop(u"^(?<text>\\w+)\\[(?<code>\\w+)\\]="_s,
                                                QRegularExpression::MultilineOption);
        static const QRegularExpression metainfo(u"<(?<text>\\w+) xml:lang=\"(?<code>\\w+)\""_s);
        for (const auto& [file, marked] : {std::pair{u"packaging/tidystick.desktop"_s, desktop},
                                           std::pair{u"packaging/tidystick.metainfo.xml.in"_s, metainfo}}) {
            const QMap<QString, QStringList> texts = languages_by_text(file, marked);
            QVERIFY2(!texts.isEmpty(), qPrintable(file));
            for (const auto& [text, codes] : texts.asKeyValueRange()) {
                QVERIFY2(codes == listed, qPrintable(file + u": "_s + text + u" in "_s + codes.join(u' ')));
            }
        }
        // The manual, which the privacy statements and the website are made from.
        for (const char* code : languages) {
            QVERIFY2(QFile::exists(sources_folder() + u"/help/%1/index.html"_s.arg(QString::fromLatin1(code))), code);
        }
    }

    // A text without a translation, or one left unfinished, makes a program half in English.
    void every_text_is_translated_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<int>("plural_forms");
        QTest::addColumn<bool>("plural_only");
        for (const Language& language : translated_languages) {
            QTest::newRow(qPrintable(language.code)) << language.code << language.plural_forms << false;
        }
        // English holds its plural forms alone: a new one comes from lupdate unfinished and would show as "1 file(s)".
        QTest::newRow("en") << u"en"_s << english_plural_forms << true;
    }

    void every_text_is_translated() {
        QFETCH(const QString, code);
        QFETCH(const int, plural_forms);
        QFETCH(const bool, plural_only);
        QTranslator translator;
        QVERIFY(translator.load(u":/i18n/tidystick_%1.qm"_s.arg(code)));
        QFile file(sources_folder() + u"/i18n/tidystick_%1.ts"_s.arg(code));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString texts = QString::fromUtf8(file.readAll());
        QVERIFY(!texts.contains(u"unfinished"_s));
        QVERIFY(!texts.contains(u"<translation></translation>"_s));
        QVERIFY(!texts.contains(u"<numerusform></numerusform>"_s));
        QVERIFY(texts.contains(u"language=\"%1\""_s.arg(code)));
        // As many places for names and numbers as the English text has, in every plural form, and the plural forms of the
        // language.
        static const QRegularExpression message(u"<message([^>]*)>\\s*<source>(.*?)</source>.*?</message>"_s,
                                                QRegularExpression::DotMatchesEverythingOption);
        static const QRegularExpression plural_form(u"<numerusform>(.*?)</numerusform>"_s,
                                                    QRegularExpression::DotMatchesEverythingOption);
        static const QRegularExpression single_form(u"<translation(?: [^>]*)?>(.*?)</translation>"_s,
                                                    QRegularExpression::DotMatchesEverythingOption);
        int messages = 0;
        for (const QRegularExpressionMatch& match : message.globalMatch(texts)) {
            ++messages;
            const QString source = match.captured(2);
            const bool plural = match.captured(1).contains(u"numerus"_s);
            const QString translated = match.captured(0).section(u"</source>"_s, 1);
            QStringList forms;
            for (const QRegularExpressionMatch& one : (plural ? plural_form : single_form).globalMatch(translated)) {
                forms << one.captured(1);
            }
            QVERIFY2(plural || !plural_only, qPrintable(source));
            QCOMPARE_EQ(forms.size(), plural ? plural_forms : 1);
            // Every placeholder of the source, %1 to %9, %L1 to %L9 and %n, in the translation the same number of times.
            static const QRegularExpression place(u"%L?\\d+|%n"_s);
            QStringList source_places = [&source] {
                QStringList found;
                for (const QRegularExpressionMatch& one : place.globalMatch(source)) {
                    found << one.captured(0);
                }
                return found;
            }();
            for (const QString& one : forms) {
                QStringList translated_places;
                for (const QRegularExpressionMatch& match : place.globalMatch(one)) {
                    translated_places << match.captured(0);
                }
                std::ranges::sort(source_places);
                std::ranges::sort(translated_places);
                QCOMPARE_EQ(translated_places, source_places);
            }
        }
        QVERIFY(messages > (plural_only ? 0 : fewest_messages));
        if (plural_only) {
            return;
        }
        QCOMPARE_NE(translator.translate("tidystick::MainWindow", "Safe to unplug"), u"Safe to unplug"_s);
        // Qt's own buttons: ours stand in front of a Qt translation that lacks them.
        for (const QtText& qt_text : qt_button_texts()) {
            QVERIFY2(!translator.translate(qt_text.context, qt_text.text).isEmpty(), qt_text.text);
            QCOMPARE_NE(translator.translate(qt_text.context, qt_text.text), QString::fromLatin1(qt_text.text));
        }
    }

    // The files hold exactly the texts of the sources: a new text, or one that went, shows here, not only as
    // English in a window.
    void the_files_hold_the_texts_of_the_sources_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<bool>("plural_only");
        for (const char* code : languages) {
            QTest::newRow(code) << QString::fromLatin1(code) << (code == languages.front());
        }
    }

    void the_files_hold_the_texts_of_the_sources() {
        QFETCH(const QString, code);
        QFETCH(const bool, plural_only);
        const QString lupdate = QStringLiteral(TIDYSTICK_LUPDATE);
        if (!QFile::exists(lupdate)) {
            QSKIP("lupdate is not installed");
        }
        const QTemporaryDir folder;
        QVERIFY(folder.isValid());
        const QString committed = sources_folder() + u"/i18n/tidystick_%1.ts"_s.arg(code);
        const QString copy = folder.filePath(u"copy.ts"_s);
        QVERIFY(QFile::copy(committed, copy));
        QStringList arguments{u"-locations"_s, u"none"_s, u"-no-obsolete"_s};
        if (plural_only) {
            arguments << u"-pluralonly"_s;
        }
        arguments << u"core"_s << u"app"_s << u"-ts"_s << copy;
        QProcess process;
        process.setWorkingDirectory(sources_folder());
        process.start(lupdate, arguments);
        QVERIFY(process.waitForFinished(process_wait_milliseconds));
        QCOMPARE(process.exitCode(), 0);
        // Run "cmake --build build --target tidystick_lupdate" and translate what is new when this fails.
        QCOMPARE(QFile(copy).size(), QFile(committed).size());
        QFile first(copy);
        QFile second(committed);
        QVERIFY(first.open(QIODevice::ReadOnly));
        QVERIFY(second.open(QIODevice::ReadOnly));
        QCOMPARE(first.readAll(), second.readAll());
    }

    // Every standard button the program names is a button Qt's own translation, or ours, has a text for.
    void the_standard_buttons_of_the_sources_are_covered() {
        const QDir folder(sources_folder() + u"/app"_s);
        static const QRegularExpression button(u"(?:QDialogButtonBox|QMessageBox)::(Cancel|Close|Ok|Yes|No|Save|Apply|Discard|Open|Abort|Retry|Ignore|Help|Reset|YesToAll|NoToAll|SaveAll|RestoreDefaults)\\b"_s);
        std::set<QString> used;
        for (const QString& name : folder.entryList({u"*.cpp"_s})) {
            QFile source(folder.filePath(name));
            QVERIFY(source.open(QIODevice::ReadOnly));
            for (const QRegularExpressionMatch& match : button.globalMatch(QString::fromUtf8(source.readAll()))) {
                used.insert(match.captured(1));
            }
        }
        QVERIFY(!used.empty());
        // On a GNOME desktop Qt takes the texts from its own context, so each button is listed in both.
        for (const char* context : {"QPlatformTheme", "QGnomeTheme"}) {
            std::set<QString> covered;
            for (const QtText& qt_text : qt_button_texts()) {
                if (QByteArray(qt_text.context) == context) {
                    covered.insert(QString::fromLatin1(qt_text.text).remove(u'&'));
                }
            }
            QVERIFY2(used == covered, context);
        }
    }

    // The window demo, which the stills are made with, loads Qt's texts through the same function as the program, and
    // both do it before the window is made: its texts are translated when they are first asked for.
    void the_program_and_the_demo_load_the_languages_through_one_function() {
        for (const QString& name : {u"app/main.cpp"_s, u"tests/window_demo.cpp"_s}) {
            QFile source(sources_folder() + u'/' + name);
            QVERIFY(source.open(QIODevice::ReadOnly));
            const QString contents = QString::fromUtf8(source.readAll());
            QVERIFY2(contents.contains("install_translations("), qPrintable(name));
            QVERIFY2(contents.indexOf("install_translations(") < contents.indexOf("MainWindow window"), qPrintable(name));
        }
    }

    // Each row: the locale settings the program is started with, and the texts and the collation it then uses.
    void the_settings_pick_the_language_data() {
        QTest::addColumn<QStringList>("settings");
        QTest::addColumn<QString>("licence");
        QTest::addColumn<QString>("cancel");
        QTest::addColumn<QString>("close");
        QTest::addColumn<QString>("collation");
        const QString english_licence = u"Licence"_s;
        const QString english_cancel = u"Cancel"_s;
        const QString english_close = u"Close"_s;
        const QString slovak_licence = u"Licencia"_s;
        const QString german_licence = u"Lizenz"_s;
        QTest::newRow("LANG sk") << QStringList{u"LANG=sk_SK.UTF-8"_s} << slovak_licence << u"Zrušiť"_s << u"Zavrieť"_s << u"sk_SK"_s;
        QTest::newRow("LANG de") << QStringList{u"LANG=de_DE.UTF-8"_s} << german_licence << u"Abbrechen"_s << u"Schließen"_s << u"de_DE"_s;
        QTest::newRow("LANG en") << QStringList{u"LANG=en_US.UTF-8"_s} << english_licence << english_cancel << english_close << u"en_US"_s;
        QTest::newRow("LANG C") << QStringList{u"LANG=C"_s} << english_licence << english_cancel << english_close << u"en_US"_s;
        QTest::newRow("nothing set") << QStringList{} << english_licence << english_cancel << english_close << u"en_US"_s;
        QTest::newRow("LC_ALL over LANG") << QStringList{u"LC_ALL=de_DE.UTF-8"_s, u"LANG=sk_SK.UTF-8"_s} << german_licence
                                          << u"Abbrechen"_s << u"Schließen"_s << u"de_DE"_s;
        QTest::newRow("LC_MESSAGES over LANG, LC_COLLATE apart")
            << QStringList{u"LC_MESSAGES=sk_SK.UTF-8"_s, u"LC_COLLATE=de_DE.UTF-8"_s, u"LANG=en_US.UTF-8"_s} << slovak_licence
            << u"Zrušiť"_s << u"Zavrieť"_s << u"de_DE"_s;
        QTest::newRow("LANGUAGE list in order")
            << QStringList{u"LANGUAGE=de:sk"_s, u"LANG=sk_SK.UTF-8"_s} << german_licence << u"Abbrechen"_s << u"Schließen"_s << u"sk_SK"_s;
        QTest::newRow("LANGUAGE skips what is not there")
            << QStringList{u"LANGUAGE=fr:sk:de"_s, u"LANG=en_US.UTF-8"_s} << slovak_licence << u"Zrušiť"_s << u"Zavrieť"_s << u"en_US"_s;
        QTest::newRow("LANGUAGE ignored in the C locale")
            << QStringList{u"LANGUAGE=de"_s, u"LANG=C"_s} << english_licence << english_cancel << english_close << u"en_US"_s;
        QTest::newRow("LANGUAGE ignored in C.UTF-8 too")
            << QStringList{u"LANGUAGE=de"_s, u"LANG=C.UTF-8"_s} << english_licence << english_cancel << english_close << u"en_US"_s;
        QTest::newRow("LC_ALL C over LANGUAGE")
            << QStringList{u"LC_ALL=C"_s, u"LANGUAGE=de"_s, u"LANG=de_DE.UTF-8"_s} << english_licence << english_cancel << english_close
            << u"en_US"_s;
    }

    void the_settings_pick_the_language() {
        QFETCH(const QStringList, settings);
        QFETCH(const QString, licence);
        QFETCH(const QString, cancel);
        QFETCH(const QString, close);
        QFETCH(const QString, collation);
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        for (const QString& name : {u"LC_ALL"_s, u"LC_MESSAGES"_s, u"LC_COLLATE"_s, u"LC_CTYPE"_s, u"LANGUAGE"_s, u"LANG"_s}) {
            environment.remove(name);
        }
        for (const QString& setting : settings) {
            environment.insert(setting.section(u'=', 0, 0), setting.section(u'=', 1));
        }
        environment.insert(u"QT_QPA_PLATFORM"_s, u"offscreen"_s);
        QProcess process;
        process.setProcessEnvironment(environment);
        process.start(QCoreApplication::applicationFilePath(), {QString::fromLatin1(probe_argument)});
        QVERIFY(process.waitForFinished(process_wait_milliseconds));
        QCOMPARE(process.exitCode(), 0);
        const QStringList lines = QString::fromUtf8(process.readAllStandardOutput()).trimmed().split(u'\n');
        QCOMPARE(lines, (QStringList{licence, cancel, close, collation}));
    }

    // Help > About shows the version history of the language the window's texts are in.
    void the_version_history_is_in_the_window_s_language_data() {
        QTest::addColumn<QLocale>("locale");
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("introduction");
        QTest::newRow("en") << QLocale(QLocale::English) << u"Version history"_s << u"What changed in each release"_s;
        QTest::newRow("sk") << QLocale(QLocale::Slovak) << u"História verzií"_s << u"Čo sa v ktorom vydaní zmenilo"_s;
        QTest::newRow("de") << QLocale(QLocale::German) << u"Versionsgeschichte"_s << u"Was sich in jeder Version"_s;
    }

    void the_version_history_is_in_the_window_s_language() {
        QFETCH(const QLocale, locale);
        QFETCH(const QString, name);
        QFETCH(const QString, introduction);
        for (QTranslator* translator : QCoreApplication::instance()->findChildren<QTranslator*>()) {
            QCoreApplication::removeTranslator(translator);
            delete translator;
        }
        install_translations(*QCoreApplication::instance(), locale);
        const AboutDialog about;
        auto* button = about.findChild<QPushButton*>(u"showHistory"_s);
        QVERIFY(button);
        QCOMPARE(button->text(), name);
        button->click();
        auto* history = about.findChild<QTextBrowser*>(u"versionHistory"_s);
        QVERIFY(history);
        QCOMPARE(history->accessibleName(), name);
        QCOMPARE(history->window()->windowTitle(), name);
        QVERIFY2(history->toPlainText().startsWith(introduction), qPrintable(history->toPlainText().left(80)));
    }

    // Two controls of one window, or two entries of one menu, with the same accelerator: Alt plus the letter would
    // reach only one of them.
    void accelerators_do_not_clash_data() {
        QTest::addColumn<QLocale>("locale");
        for (const char* code : languages) {
            QTest::newRow(code) << QLocale(QString::fromLatin1(code));
        }
    }

    void accelerators_do_not_clash() {
        QFETCH(const QLocale, locale);
        for (QTranslator* translator : QCoreApplication::instance()->findChildren<QTranslator*>()) {
            QCoreApplication::removeTranslator(translator);
            delete translator;
        }
        install_translations(*QCoreApplication::instance(), locale);
        FakeDrives drives;
        MainWindow window(drives);
        window.show();
        QStringList clashes;
        // One scope: the menu bar, and the labels and buttons of the window.
        QStringList scope;
        for (const QAction* action : window.menuBar()->actions()) {
            scope << action->text();
        }
        for (const QLabel* label : window.findChildren<QLabel*>()) {
            if (label->buddy() != nullptr) {
                scope << label->text();
            }
        }
        for (const QAbstractButton* button : window.findChildren<QAbstractButton*>()) {
            scope << button->text();
        }
        clashes << accelerator_clashes(scope, u"window"_s);
        // The drive selector's key is a shortcut of its own, not a label's buddy: it belongs to the same scope.
        for (const QShortcut* shortcut : window.findChildren<QShortcut*>()) {
            const QString key = shortcut->key().toString();
            for (const QString& text : scope) {
                if (QKeySequence::mnemonic(text).toString() == key) {
                    clashes << u"window: %1 for the drive selector's shortcut and \"%2\""_s.arg(key, text);
                }
            }
        }
        // Every menu, and the menus inside it, is a scope of its own.
        const QList<QMenu*> menus = window.menuBar()->findChildren<QMenu*>();
        QVERIFY(!menus.isEmpty());
        // The action that deletes is the one that takes an entry out of the list, for an entry that is new.
        const QString deletes = QCoreApplication::translate("tidystick::MainWindow", "De&lete");
        const QString takes_out = QCoreApplication::translate("tidystick::MainWindow", "Take out of the &list");
        for (const QMenu* menu : menus) {
            for (const QString& variant : {deletes, takes_out}) {
                QStringList entries;
                for (const QAction* action : menu->actions()) {
                    entries << (action->text() == deletes ? variant : action->text());
                }
                clashes << accelerator_clashes(entries, menu->title());
            }
        }
        // The questions.
        tidystick::Drive drive;
        drive.id = u"drive"_s;
        drive.label = u"MUSIC"_s;
        drive.size = card_bytes;
        drive.part_size = drive.size;
        drive.file_system = u"vfat"_s;
        const PrepareDialog::Subject subject{.drive = drive};
        PrepareDialog prepare(subject);
        RenameDriveDialog rename(drive, FileSystemKind::fat);
        for (const QDialog* dialog : {static_cast<const QDialog*>(&prepare), static_cast<const QDialog*>(&rename)}) {
            QStringList texts;
            for (const QLabel* label : dialog->findChildren<QLabel*>()) {
                if (label->buddy() != nullptr) {
                    texts << label->text();
                }
            }
            for (const QAbstractButton* button : dialog->findChildren<QAbstractButton*>()) {
                texts << button->text();
            }
            // On a GNOME desktop the standard buttons carry accelerators of their own.
            texts << QCoreApplication::translate("QGnomeTheme", "&Cancel");
            clashes << accelerator_clashes(texts, dialog->windowTitle());
        }
        // The conversion settings: each format's page with the buttons below, as a hidden page's keys do nothing.
        const ConversionDialog conversion{ConversionSettings{}};
        const auto* formats = conversion.findChild<QTabWidget*>(u"formats"_s);
        QVERIFY(formats != nullptr);
        for (int page = 0; page < formats->count(); ++page) {
            QStringList texts;
            for (const QLabel* label : formats->widget(page)->findChildren<QLabel*>()) {
                if (label->buddy() != nullptr) {
                    texts << label->text();
                }
            }
            for (const QAbstractButton* button : conversion.findChildren<QAbstractButton*>()) {
                texts << button->text();
            }
            texts << QCoreApplication::translate("QGnomeTheme", "&Cancel");
            clashes << accelerator_clashes(texts, conversion.windowTitle() + u": "_s + formats->tabText(page));
        }
        const AboutDialog about;
        QStringList about_texts;
        for (const QAbstractButton* button : about.findChildren<QAbstractButton*>()) {
            about_texts << button->text();
        }
        about_texts << QCoreApplication::translate("QGnomeTheme", "&Close");
        clashes << accelerator_clashes(about_texts, about.windowTitle());
        // The details window: its own buttons beside the standard Close.
        Background reader;
        const InfoDialog details(InfoSubject{.drive = drive}, reader);
        QStringList details_texts;
        for (const QAbstractButton* button : details.findChildren<QAbstractButton*>()) {
            details_texts << button->text();
        }
        details_texts << QCoreApplication::translate("QGnomeTheme", "&Close");
        clashes << accelerator_clashes(details_texts, details.windowTitle());
        clashes.removeDuplicates();
        QVERIFY2(clashes.isEmpty(), qPrintable(clashes.join(u'\n')));
    }

    // The order of names follows LC_COLLATE, as POSIX says for the collation category: LC_ALL over it, then LANG.
    void the_collation_setting_is_read_as_posix_says_data() {
        QTest::addColumn<QByteArray>("lc_all");
        QTest::addColumn<QByteArray>("lc_collate");
        QTest::addColumn<QByteArray>("lang");
        QTest::addColumn<QString>("name");
        QTest::newRow("nothing") << QByteArray() << QByteArray() << QByteArray() << u"en_US"_s;
        QTest::newRow("LANG alone") << QByteArray() << QByteArray() << QByteArray("sk_SK.UTF-8") << u"sk_SK"_s;
        QTest::newRow("LC_COLLATE over LANG") << QByteArray() << QByteArray("sk_SK.UTF-8") << QByteArray("de_DE.UTF-8") << u"sk_SK"_s;
        QTest::newRow("LC_ALL over both") << QByteArray("de_DE.UTF-8") << QByteArray("sk_SK") << QByteArray("en_US") << u"de_DE"_s;
        QTest::newRow("an empty LC_ALL counts as unset") << QByteArray() << QByteArray("de_DE") << QByteArray("sk_SK") << u"de_DE"_s;
        QTest::newRow("modifier") << QByteArray() << QByteArray() << QByteArray("sk_SK@euro") << u"sk_SK"_s;
        QTest::newRow("codeset and modifier") << QByteArray() << QByteArray() << QByteArray("de_DE.UTF-8@euro") << u"de_DE"_s;
        QTest::newRow("language alone") << QByteArray() << QByteArray() << QByteArray("sk") << u"sk_SK"_s;
        QTest::newRow("C is bytes: English") << QByteArray("C") << QByteArray("sk_SK") << QByteArray("sk_SK") << u"en_US"_s;
        QTest::newRow("C.UTF-8 is bytes: English") << QByteArray() << QByteArray() << QByteArray("C.UTF-8") << u"en_US"_s;
        QTest::newRow("POSIX is bytes: English") << QByteArray() << QByteArray("POSIX") << QByteArray("sk_SK") << u"en_US"_s;
        QTest::newRow("unknown is English") << QByteArray() << QByteArray() << QByteArray("xx_YY") << u"en_US"_s;
    }

    void the_collation_setting_is_read_as_posix_says() {
        QFETCH(const QByteArray, lc_all);
        QFETCH(const QByteArray, lc_collate);
        QFETCH(const QByteArray, lang);
        QFETCH(const QString, name);
        QCOMPARE(collation_locale(lc_all, lc_collate, lang).name(), name);
    }

    // Slovak puts "ch" after "h"; English puts it before.
    void names_are_ordered_by_the_collation_locale() {
        const QString slovak_pair_first = u"hrad"_s;
        const QString slovak_pair_second = u"chata"_s;
        const NameOrder slovak(collation_locale(QByteArray(), QByteArray("sk_SK.UTF-8"), QByteArray("en_US.UTF-8")));
        const NameOrder english(collation_locale(QByteArray(), QByteArray(), QByteArray("en_US.UTF-8")));
        if (slovak(slovak_pair_second, slovak_pair_first) == english(slovak_pair_second, slovak_pair_first)) {
            QSKIP("this Qt has no collation rules for Slovak");
        }
        QVERIFY(slovak(slovak_pair_first, slovak_pair_second));
        QVERIFY(english(slovak_pair_second, slovak_pair_first));
        // Numbers count as numbers in both.
        QVERIFY(slovak(u"track 2"_s, u"track 10"_s));
        QVERIFY(english(u"track 2"_s, u"track 10"_s));
    }
};

// What the program does under the settings it was started with: its own text, Qt's buttons through real widgets, and
// the collation locale.
int probe(int argc, char** argv) {
    const QApplication application(argc, argv);
    install_translations(*QCoreApplication::instance(), messages_locale_from_environment());
    const QDialogButtonBox buttons(QDialogButtonBox::Cancel | QDialogButtonBox::Close);
    QTextStream out(stdout);
    out << QCoreApplication::translate("tidystick::AboutDialog", "Licence") << '\n'
        << buttons.button(QDialogButtonBox::Cancel)->text() << '\n'
        << buttons.button(QDialogButtonBox::Close)->text() << '\n'
        << collation_locale_from_environment().name() << '\n';
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const std::span arguments(argv, static_cast<std::size_t>(argc));
    if (arguments.size() > 1 && QByteArray(arguments[1]) == probe_argument) {
        return probe(argc, argv);
    }
    qputenv("QT_QPA_PLATFORM", "offscreen");
    const QApplication application(argc, argv);
    TranslationsTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "translations_test.moc"
