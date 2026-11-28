#include <QtTest>
#include "core/core.h"
#include "core/store.h"
using namespace reword;
class CoreTest : public QObject {
    Q_OBJECT
  private slots:
    void inputMethodBoundarySharesTextProtections() {
        const auto text = QString::fromUtf8("🙂 teh rest");
        const auto english = wordBeforeBoundary(text, 6, u' ');
        QVERIFY(english);
        QCOMPARE(english->token, QString("teh"));
        QCOMPARE(english->start, 3);
        const auto persian = wordBeforeBoundary(QString::fromUtf8("سلام"), 4, u'،');
        QVERIFY(persian);
        QCOMPARE(persian->token, QString::fromUtf8("سلام"));
        QVERIFY(!wordBeforeBoundary(text, 1, u' '));
        QVERIFY(!wordBeforeBoundary(QString("https://example.com"), 19, u' '));
        QVERIFY(!wordBeforeBoundary(QString("teh"), 3, u'x'));
    }
    void shortcutDecisionPersistsWithoutEnablingLegacyLiveAccess() {
        QTemporaryDir data;
        Store reader(data.path()), writer(data.path());
        writer.discover("/synthetic-app", "Synthetic app");
        const auto before = reader.value("configRevision", 0).toLongLong();
        writer.decide("/synthetic-app", "shortcut");
        QCOMPARE(reader.applications().first().toMap()["decision"].toString(), QString("shortcut"));
        QCOMPARE(reader.applicationMode("/synthetic-app"), ApplicationMode::ShortcutOnly);
        QVERIFY(reader.selectionAllowed("/synthetic-app"));
        QVERIFY(!reader.allowed("/synthetic-app"));
        QVERIFY(!reader.shouldAsk("/synthetic-app"));
        QVERIFY(reader.value("configRevision", 0).toLongLong() > before);
        Store reopened(data.path());
        QCOMPARE(reopened.applicationMode("/synthetic-app"), ApplicationMode::ShortcutOnly);
        writer.decide("/synthetic-app", "deny");
        QCOMPARE(reader.applicationMode("/synthetic-app"), ApplicationMode::Disabled);
        QVERIFY(!reader.selectionAllowed("/synthetic-app"));
        writer.decide("/synthetic-app", "allow");
        QCOMPARE(reader.applicationMode("/synthetic-app"), ApplicationMode::Automatic);
        const auto beforeRemove = reader.value("configRevision", 0).toLongLong();
        writer.removeApplication("/synthetic-app");
        QVERIFY(reader.applications().isEmpty());
        QVERIFY(!reader.selectionAllowed("/synthetic-app"));
        QCOMPARE(reader.value("configRevision", 0).toLongLong(), beforeRemove + 1);
        reader.discover("/synthetic-app", "Synthetic app");
        QVERIFY(reader.shouldAsk("/synthetic-app"));
        QVERIFY(!reader.allowed("/synthetic-app"));
    }
    void shortcutSettingsPairKeysWithCurrentRevision() {
        QTemporaryDir data;
        Store reader(data.path()), writer(data.path());
        const auto initial = reader.pollShortcutSettings();
        QCOMPARE(initial.keys, (QStringList{"Ctrl+Alt+R", "Ctrl+Alt+Z", "Ctrl+Alt+Shift+P"}));
        QCOMPARE(initial.revision, 0);
        writer.setCorrectionOption("undoShortcut", "Ctrl+Alt+K");
        const auto changed = reader.pollShortcutSettings();
        QCOMPARE(changed.keys, (QStringList{"Ctrl+Alt+R", "Ctrl+Alt+K", "Ctrl+Alt+Shift+P"}));
        QCOMPARE(changed.revision, initial.revision + 1);
        QVERIFY(!reader.restoreShortcuts(changed.keys, initial.revision, initial.keys));
        QVERIFY(reader.restoreShortcuts(changed.keys, changed.revision, initial.keys));
        const auto restored = reader.pollShortcutSettings();
        QCOMPARE(restored.keys, initial.keys);
        QCOMPARE(restored.revision, changed.revision + 1);
        QCOMPARE(writer.pollShortcutSettings().keys, initial.keys);
        reader.setValue("fixShortcut", "Ctrl+Alt+F");
        QCOMPARE(reader.pollShortcutSettings().keys[0], QString("Ctrl+Alt+F"));
        QCOMPARE(writer.pollShortcutSettings().keys[0], QString("Ctrl+Alt+F"));
    }
    void nativePolicyObservesCrossConnectionChanges() {
        QTemporaryDir data;
        Store reader(data.path()), writer(data.path());
        const QString app = "/synthetic-browser";
        constexpr qint64 now = 1000;
        auto policy = reader.nativePolicy(app, now);
        QCOMPARE(policy.mode, ApplicationMode::Disabled);
        QVERIFY(!policy.discovered);
        QCOMPARE(policy.revision, 0);
        QVERIFY(policy.browsers);
        QVERIFY(!policy.paused);
        writer.discover(app, "Synthetic browser");
        QVERIFY(reader.nativePolicy(app, now).discovered);
        writer.decide(app, "shortcut");
        writer.setCorrectionOption("browsers", false);
        writer.setCorrectionOption("pauseUntil", now + 1);
        policy = reader.nativePolicy(app, now);
        QCOMPARE(policy.mode, ApplicationMode::ShortcutOnly);
        QCOMPARE(policy.revision, 3);
        QVERIFY(!policy.browsers);
        QVERIFY(policy.paused);
        QVERIFY(!reader.nativePolicy(app, now + 1).paused);
        writer.pause(-1);
        writer.decide(app, "allow");
        policy = reader.nativePolicy(app, now);
        QCOMPARE(policy.mode, ApplicationMode::Automatic);
        QVERIFY(policy.paused);
        writer.removeApplication(app);
        policy = reader.nativePolicy(app, now);
        QCOMPARE(policy.mode, ApplicationMode::Disabled);
        QVERIFY(!policy.discovered);
        QCOMPARE(policy.revision, 6);
    }
    void optionsObserveOtherConnectionChangesWithoutCaching() {
        QTemporaryDir data;
        Store reader(data.path()), writer(data.path());
        QVERIFY(reader.options().english);
        writer.setValue("english", false);
        writer.setValue("persian", false);
        writer.setValue("historyCount", 999999);
        writer.setValue("maxCharacters", 999999);
        auto options = reader.options();
        QVERIFY(!options.english);
        QVERIFY(!options.persian);
        QCOMPARE(options.historyCount, 500);
        QCOMPARE(options.maxCharacters, MaxPassageCharacters);
        writer.setValue("english", true);
        writer.setValue("historyCount", 0);
        QVERIFY(reader.options().english);
        QCOMPARE(reader.options().historyCount, 1);
    }
    void personalDictionaryChangesInvalidatePreparedCorrections() {
        QTemporaryDir data;
        Store reader(data.path()), writer(data.path());
        const auto revision = [&] { return reader.value("configRevision", 0).toLongLong(); };
        const auto initial = revision();
        writer.addWord("Teh");
        QVERIFY(reader.words().contains("teh"));
        QCOMPARE(revision(), initial + 1);
        writer.addWord("teh");
        QCOMPARE(revision(), initial + 1);
        writer.removeWord("teh");
        QCOMPARE(revision(), initial + 2);
        writer.replacement("teh", "that");
        QCOMPARE(reader.replacements().value("teh"), QString("that"));
        QCOMPARE(revision(), initial + 3);
        writer.replacement("teh", "that");
        QCOMPARE(revision(), initial + 3);
        writer.replacement("teh", "");
        QVERIFY(!reader.replacements().contains("teh"));
        QCOMPARE(revision(), initial + 4);
        writer.setCorrectionOption("english", false);
        QVERIFY(!reader.options().english);
        QCOMPARE(revision(), initial + 5);
        writer.setCorrectionOption("english", false);
        QCOMPARE(revision(), initial + 5);
    }
    void pauseAndResumeInvalidatePreparedCorrections() {
        QTemporaryDir data;
        Store reader(data.path()), writer(data.path());
        const auto revision = [&] { return reader.value("configRevision", 0).toLongLong(); };
        const auto initial = revision();
        writer.pause(-1);
        QVERIFY(reader.paused());
        QCOMPARE(revision(), initial + 1);
        writer.pause(-1);
        QCOMPARE(revision(), initial + 1);
        writer.pause(0);
        QVERIFY(!reader.paused());
        QCOMPARE(revision(), initial + 2);
    }
    void oversizedOptionsDoNotBypassOperationCeiling() {
        Engine engine;
        Options options;
        options.maxCharacters = 100000;
        const QString text(50001, 'x');
        auto result = engine.text(text, options);
        QVERIFY(!result.error.isEmpty());
        QVERIFY(!result.changed);
        QCOMPARE(result.corrected, text);
    }

    void engineLanguageAndProtection() {
        Engine e;
        Options o;
        QVERIFY(e.englishAvailable());
        QVERIFY(e.persianAvailable());
        QCOMPARE(e.word("teh", o), QString("the"));
        QCOMPARE(e.word("TEH", o), QString("THE"));
        QCOMPARE(e.word("computre", o), QString("computer"));
        QCOMPARE(e.word("accomodation", o), QString("accommodation"));
        QCOMPARE(e.word(QString::fromUtf8("سلاام"), o), QString::fromUtf8("سلام"));
        QCOMPARE(e.word("Teh", o), QString("The"));
        QCOMPARE(e.word("london", o), QString("london"));
        QCOMPARE(e.word("user@teh.com", o), QString("user@teh.com"));
        o.english = false;
        QCOMPARE(e.word("teh", o), QString("teh"));
        o.english = true;
        e.setPersonal({"teh"}, {});
        QCOMPARE(e.word("teh", o), QString("teh"));
    }
    void textRulesAndBounds() {
        Engine e;
        Options o;
        o.spelling = false;
        QCOMPARE(e.text("im here", o).corrected, QString("I am here"));
        o.abbreviations = false;
        QCOMPARE(e.text("im here", o).corrected, QString("im here"));
        o.capitalization = true;
        QCOMPARE(e.text("hello. world", o).corrected, QString("Hello. World"));
        o.persian = false;
        o.normalizePersian = true;
        QCOMPARE(e.text(QString::fromUtf8("كي"), o).corrected, QString::fromUtf8("كي"));
        o.persian = true;
        QCOMPARE(e.text(QString::fromUtf8("كي"), o).corrected, QString::fromUtf8("کی"));
        o.maxCharacters = 3;
        auto tooBig = e.text("hello", o);
        QVERIFY(!tooBig.error.isEmpty());
        QCOMPARE(tooBig.corrected, QString("hello"));
        std::atomic_bool cancel{true};
        o.maxCharacters = 50000;
        QVERIFY(!e.text("hello", o, &cancel).error.isEmpty());
        o.capitalization = false;
        o.periods = false;
        o.commas = false;
        o.spacing = true;
        QCOMPARE(e.text("hello  .. world ,,", o).corrected, QString("hello  .. world ,,"));
    }
    void punctuationCategoriesAreIndependent() {
        Engine e;
        Options o;
        o.spelling = false;
        o.abbreviations = false;
        o.periods = true;
        o.spacing = true;
        QCOMPARE(e.text("hello ! world ?", o).corrected, QString("hello ! world ?"));
        o.questionMarks = true;
        QCOMPARE(e.text("hello ! world ?", o).corrected, QString("hello ! world?"));
        o.paragraphPeriods = true;
        QCOMPARE(e.text("This is a sentence", o).corrected, QString("This is a sentence."));
        o.periods = false;
        QCOMPARE(e.text("This is a sentence", o).corrected, QString("This is a sentence"));
        o.commas = true;
        o.introductoryCommas = true;
        QCOMPARE(e.text("However this works", o).corrected, QString("However, this works"));
        o.english = false;
        QCOMPARE(e.text("However this works", o).corrected, QString("However this works"));
        QCOMPARE(e.text(QString::fromUtf8("بنابراین این درست است"), o).corrected,
                 QString::fromUtf8("بنابراین، این درست است"));
        o.persian = false;
        QCOMPARE(e.text(QString::fromUtf8("بنابراین این درست است"), o).corrected,
                 QString::fromUtf8("بنابراین این درست است"));
    }
    void persianHalfSpaceRespectsLanguageSwitch() {
        Engine e;
        Options o;
        o.spelling = false;
        o.halfSpace = true;
        QCOMPARE(e.text(QString::fromUtf8("می روم"), o).corrected,
                 QString::fromUtf8("می‌روم"));
        o.persian = false;
        QCOMPARE(e.text(QString::fromUtf8("می روم"), o).corrected, QString::fromUtf8("می روم"));
    }
    void protectedTextSurvivesEveryRule() {
        Engine e;
        Options o;
        o.spelling = false;
        o.abbreviations = false;
        o.capitalization = true;
        o.periods = true;
        o.commas = true;
        o.spacing = true;
        o.halfSpace = true;
        for (const auto &s :
             QStringList{"https://example.com/file", "../teh/file", "printf(\"hello,,world\")",
                         "`teh code`", "```teh code```"})
            QCOMPARE(e.text(s, o).corrected, s);
        o.english = false;
        o.persian = false;
        QCOMPARE(e.text("hello.. world,,", o).corrected, QString("hello.. world,,"));
    }
    void persistenceConsentPauseAndRetention() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Options o;
        o.historyCount = 2;
        Store s(dir.path());
        s.discover("/app", "App");
        QVERIFY(!s.allowed("/app"));
        QVERIFY(s.shouldAsk("/app", QDate(2026, 10, 15)));
        s.decide("/app", "later", QDate(2026, 10, 15));
        QVERIFY(!s.shouldAsk("/app", QDate(2026, 10, 15)));
        QVERIFY(s.shouldAsk("/app", QDate(2026, 10, 16)));
        s.decide("/app", "deny");
        QVERIFY(!s.shouldAsk("/app", QDate(2030, 1, 1)));
        s.decide("/app", "allow");
        QVERIFY(s.allowed("/app"));
        s.pause(10);
        QVERIFY(s.paused());
        s.pause(0);
        QVERIFY(!s.paused());
        s.pause(-1);
        QVERIFY(s.paused());
        s.pause(0);
        s.history("one", "1", o, 100);
        s.history("two", "2", o, 101);
        s.history("three", "3", o, 102);
        QCOMPARE(s.histories().size(), 2);
        QCOMPARE(s.histories().last().toMap()["original"].toString(), QString("two"));
        o.history = false;
        s.history("four", "4", o, 103);
        QCOMPARE(s.histories().size(), 2);
        o.history = true;
        o.historyDays = 1;
        s.prune(o, 100000);
        QCOMPARE(s.histories().size(), 0);
        s.history(QString(600000, 'a'), QString(600000, 'b'), o, 100001);
        o.historyMiB = 1;
        s.prune(o, 100002);
        QCOMPARE(s.histories().size(), 0);
        s.count("teh", "the", o);
        QVERIFY(s.statistics().isEmpty());
        o.statistics = true;
        s.count("teh", "the", o);
        s.count("teh", "the", o);
        QCOMPARE(s.statistics().first().toMap()["count"].toInt(), 2);
    }

    void unsafeFieldsNeverPass() {
        Field f{"app", "field", "hello", 5, -1, -1, true, false, true, true, false, true, 1};
        Options o;
        Access a{true, false, false};
        QVERIFY(safe(f, a, o));
        f.password = true;
        QVERIFY(!safe(f, a, o));
        f.password = false;
        f.known = false;
        QVERIFY(!safe(f, a, o));
        f.known = true;
        f.locked = true;
        QVERIFY(!safe(f, a, o));
        f.locked = false;
        f.focused = false;
        QVERIFY(!safe(f, a, o));
        f.focused = true;
        a.allowed = false;
        QVERIFY(!safe(f, a, o));
        a.allowed = true;
        a.paused = true;
        QVERIFY(!safe(f, a, o));
        a.paused = false;
        a.browser = true;
        o.browsers = false;
        QVERIFY(!safe(f, a, o));
    }
    void retryAlternatesAndResets() {
        RetryCycle c;
        QVERIFY(c.shouldCorrect("f", 4, "teh", 100));
        QVERIFY(!c.shouldCorrect("f", 4, "teh", 200));
        QVERIFY(c.shouldCorrect("f", 4, "teh", 300));
        QVERIFY(c.shouldCorrect("g", 4, "teh", 400));
        QVERIFY(c.shouldCorrect("g", 8, "teh", 500));
        QVERIFY(c.shouldCorrect("g", 8, "teh", 31000));
        c.reset();
        QVERIFY(c.shouldCorrect("g", 8, "teh", 31001));
    }
    void staleTargetRejected() {
        Field f{"app", "f", "text", 4, -1, -1, true, false, true, true, false, true, 1};
        Field g = f;
        QVERIFY(sameTarget(f, g));
        g.text = "edited";
        QVERIFY(!sameTarget(f, g));
        g = f;
        g.caret = 1;
        QVERIFY(!sameTarget(f, g));
        g = f;
        g.id = "another";
        QVERIFY(!sameTarget(f, g));
        g = f;
        g.password = true;
        QVERIFY(!sameTarget(f, g));
    }
};
QTEST_GUILESS_MAIN(CoreTest)
#include "core_test.moc"
