#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "platform/adapter.h"
#include "app/service.h"
#include <QTemporaryDir>
#include <QCoreApplication>
#include <QProcess>
#include <QThread>
#include <QElapsedTimer>
#include <iostream>
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    auto adapter = reword::createAdapter();
    if (adapter->supportsNativeLiveCorrection("C:\\Program Files\\Google\\Chrome\\Application\\CHROME.EXE") ||
        adapter->supportsNativeLiveCorrection("C:/Chromium/chromium.exe") ||
        !adapter->supportsNativeLiveCorrection("C:/Applications/firefox.exe")) {
        std::cerr << "FAIL: automatic browser routing did not match the supported extension hosts.\n";
        return 1;
    }
    QProcess fixture;
    fixture.start(QCoreApplication::applicationDirPath() + "/reword_win_fixture.exe", {});
    if (!fixture.waitForStarted())
        return 2;
    auto pump = [&](int milliseconds) {
        QElapsedTimer time;
        time.start();
        while (time.elapsed() < milliseconds) {
            app.processEvents();
            QThread::msleep(10);
        }
    };
    auto until = [&](auto predicate, int timeout = 5000) {
        QElapsedTimer time;
        time.start();
        do {
            pump(40);
            if (predicate())
                return true;
        } while (time.elapsed() < timeout);
        return false;
    };
    auto finish = [&](const char *message, int code) {
        std::cout << message << '\n';
        fixture.write("quit\n");
        fixture.waitForBytesWritten();
        if (!fixture.waitForFinished(2000)) {
            fixture.kill();
            fixture.waitForFinished();
        }
        return code;
    };
    reword::Field field;
    if (!until([&] {
            field = adapter->inspect(false);
            return field.app.endsWith("reword_win_fixture.exe", Qt::CaseInsensitive) &&
                   field.focused;
        }))
        return finish("FAIL: native fixture did not receive focus on this desktop.", 1);
    if (!field.text.isEmpty())
        return finish("FAIL: metadata inspection contained text.", 1);
    auto otherTarget = field;
    otherTarget.id += "-different-target";
    if (!adapter->readExpected(otherTarget).text.isEmpty())
        return finish("FAIL: expected-target read accepted a different field.", 1);
    otherTarget = field;
    otherTarget.app += "-different-application";
    if (!adapter->readExpected(otherTarget).text.isEmpty())
        return finish("FAIL: expected-target read accepted a different application.", 1);
    field = adapter->readExpected(field);
    if (!field.known || field.locked || !field.editable || field.text != "teh ") {
        std::cerr << "known=" << field.known << " locked=" << field.locked
                  << " editable=" << field.editable << " plain=" << field.plain
                  << " characters=" << field.text.size() << " caret=" << field.caret << "\n";
        return finish("FAIL: Win32 edit field was not read safely.", 1);
    }
    auto stale = field;
    stale.text = "stale";
    const auto allow = [] { return true; };
    if (adapter->replace(stale, "WRONG", 5, allow))
        return finish("FAIL: stale replacement accepted.", 1);
    bool asked = false;
    if (adapter->replace(field, "WRONG", 5, [&] { asked = true; return false; }) ||
        !asked || !reword::sameTarget(field, adapter->readExpected(field)))
        return finish("FAIL: native authorization denial did not preserve the field.", 1);
    if (adapter->replace(field, "WRONG", 5, [] {
            QThread::msleep(2 * reword::WriteAuthorizationBudgetMs);
            return true;
        }) || !reword::sameTarget(field, adapter->readExpected(field)))
        return finish("FAIL: late authorization did not preserve the field.", 1);
    bool newerTextObserved = false;
    if (adapter->replace(field, "WRONG", 5, [&] {
            fixture.write("text:newer\nsync\n");
            newerTextObserved = fixture.waitForReadyRead(300) &&
                                fixture.readLine().trimmed() == "READY";
            return newerTextObserved;
        }) || !newerTextObserved)
        return finish("FAIL: a change during authorization did not stop the edit.", 1);
    field = adapter->readExpected(field);
    if (field.text != "newer")
        return finish("FAIL: a change during authorization was overwritten.", 1);
    const auto replacement = adapter->replace(field, "the ", 4, allow);
    if (!replacement || replacement.after.id != field.id || replacement.after.text != "the " ||
        replacement.after.caret != 4)
        return finish("FAIL: native replacement was not confirmed.", 1);
    auto command = [&](const QString &text) {
        fixture.write((text + '\n').toUtf8());
        fixture.waitForBytesWritten(5000);
        pump(200);
    };
    auto emoji = QString::fromUcs4(U"🙂").repeated(40000) + "end";
    command("text:" + emoji);
    if (!until([&] { return adapter->inspect(true).text == emoji; }))
        return finish("FAIL: supplementary-character text was truncated.", 1);
    field = adapter->inspect(true);
    const QString expanded(reword::MaxPassageCharacters + 2, QLatin1Char('a'));
    const auto expandedEdit = adapter->replace(field, expanded, expanded.size(), allow);
    if (!expandedEdit || expandedEdit.after.id != field.id ||
        expandedEdit.after.text != expanded || expandedEdit.after.caret != expanded.size())
        return finish("FAIL: a replacement above the passage limit was not confirmed.", 1);
    command("text:" + QString(150000, 'a'));
    field = adapter->inspect(true);
    if (field.known || !field.text.isEmpty())
        return finish("FAIL: oversized document was accepted.", 1);
    command("text:teh ");
    if (!adapter->shortcuts("Ctrl+Alt+Shift+J", "Ctrl+Alt+Shift+K", "Ctrl+Alt+Shift+L"))
        return finish("FAIL: native test shortcuts could not register.", 1);
    INPUT inputs[8]{};
    WORD keys[]{VK_CONTROL, VK_MENU, VK_SHIFT, 'J', 'J', VK_SHIFT, VK_MENU, VK_CONTROL};
    for (int i = 0; i < 8; ++i) {
        inputs[i].type = INPUT_KEYBOARD;
        inputs[i].ki.wVk = keys[i];
        if (i >= 4)
            inputs[i].ki.dwFlags = KEYEVENTF_KEYUP;
    }
    if (SendInput(8, inputs, sizeof(INPUT)) != 8)
        return finish("FAIL: synthetic test shortcut could not be delivered.", 1);
    if (!until([&] { return adapter->takeAction() == "fix"; }))
        return finish("FAIL: registered shortcut was lost in the event loop.", 1);
    auto conflictRestoresPause = [&] {
        HWND blocker = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                       GetModuleHandleW(nullptr), nullptr);
        if (!blocker)
            return false;
        if (!RegisterHotKey(blocker, 99, MOD_CONTROL | MOD_ALT | MOD_SHIFT, 'X')) {
            DestroyWindow(blocker);
            return false;
        }
        QTemporaryDir data;
        reword::Store store(data.path());
        auto fixtureId = adapter->inspect(false).app;
        store.discover(fixtureId, "Synthetic native shortcut fixture");
        store.decide(fixtureId, "allow");
        store.setValue("fixShortcut", "Ctrl+Alt+Shift+S");
        store.setValue("undoShortcut", "Ctrl+Alt+Shift+T");
        store.setValue("pauseShortcut", "Ctrl+Alt+Shift+U");
        reword::Service service(data.path());
        bool healthy = false;
        QString message;
        QObject::connect(&service, &reword::Service::state,
                         [&](QString, bool keys) { healthy = keys; });
        QObject::connect(&service, &reword::Service::message,
                         [&](QString text) { message = text; });
        service.start();
        bool ok = until([&] { return healthy; });
        if (ok) {
            store.setValue("fixShortcut", "Ctrl+Alt+Shift+X");
            ok = until([&] {
                return healthy && store.value("fixShortcut").toString() == "Ctrl+Alt+Shift+S" &&
                       message.contains("restored", Qt::CaseInsensitive);
            });
        }
        if (ok) {
            inputs[3].ki.wVk = inputs[4].ki.wVk = 'U';
            ok = SendInput(8, inputs, sizeof(INPUT)) == 8 && until([&] { return store.paused(); });
        }
        service.stop();
        UnregisterHotKey(blocker, 99);
        DestroyWindow(blocker);
        return ok;
    };
    if (!conflictRestoresPause())
        return finish("FAIL: native shortcut conflict did not restore a working Pause shortcut.",
                      1);
    std::cout << "PASS: native Windows shortcut conflict restores settings and Pause delivery.\n";
    command("password");
    field = adapter->inspect(true);
    if (!field.password || !field.text.isEmpty())
        return finish("FAIL: password exclusion failed.", 1);
    return finish("PASS: Win32 metadata, guarded replacement, large Unicode reads, size rejection, "
                  "hotkey delivery and password exclusion.",
                  0);
}
