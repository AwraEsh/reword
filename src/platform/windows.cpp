#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <UIAutomation.h>
#include <wrl/client.h>
#include "adapter.h"
#include "windows_browser_undo.h"
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDir>
#include <QKeySequence>
#include <QFileInfo>
#include <cstring>
#include <vector>
using Microsoft::WRL::ComPtr;
namespace reword {
class WindowsAdapter final : public Adapter {
    ComPtr<IUIAutomation> automation_;
    ComPtr<IUIAutomationElement> validated_;
    bool com_ = false;
    HWND window_ = nullptr;
    QString pending_;
    UINT undoModifiers_ = 0, undoKey_ = 0;
    bool undoGrabbed_ = false;
    HWND undoOwner_ = nullptr, undoTarget_ = nullptr;
    DWORD undoBrowserPid_ = 0;
    ULONGLONG undoUntil_ = 0, nextUndoRetry_ = 0;
    std::unique_ptr<void, decltype(&CloseHandle)> undoPeer_{nullptr, CloseHandle};

    void updateUndoGrab() {
        const auto now = GetTickCount64();
        if (undoPeer_) {
            if (now < undoUntil_ && GetForegroundWindow() == undoTarget_ &&
                windowProcess(undoTarget_) == undoBrowserPid_ &&
                windowProcess(undoOwner_) == GetProcessId(undoPeer_.get()) &&
                WaitForSingleObject(undoPeer_.get(), 0) == WAIT_TIMEOUT)
                return;
            undoPeer_.reset();
        }
        if (undoKey_ && !undoGrabbed_ && now >= nextUndoRetry_) {
            undoGrabbed_ = RegisterHotKey(window_, 2, undoModifiers_, undoKey_);
            nextUndoRetry_ = now + 250;
        }
    }

    LRESULT browserUndo(HWND owner, const COPYDATASTRUCT *data) {
        if (!owner || !data || data->dwData != BrowserUndoCopyTag ||
            data->cbData != sizeof(WindowsBrowserUndoMessage) || !data->lpData)
            return FALSE;
        WindowsBrowserUndoMessage request{};
        std::memcpy(&request, data->lpData, sizeof request);
        const auto now = GetTickCount64();
        if (now - request.issued > BrowserUndoMessageTimeoutMs)
            return FALSE;
        if (!request.target) {
            if (undoPeer_ && undoOwner_ == owner && windowProcess(owner) == GetProcessId(undoPeer_.get())) {
                undoPeer_.reset();
                nextUndoRetry_ = 0;
                updateUndoGrab();
            }
            return TRUE;
        }
        const auto target = reinterpret_cast<HWND>(ULONG_PTR(request.target));
        if (target != GetForegroundWindow() || !request.browserPid ||
            windowProcess(target) != request.browserPid)
            return FALSE;
        std::unique_ptr<void, decltype(&CloseHandle)> peer(
            OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
                        windowProcess(owner)), CloseHandle);
        wchar_t image[32768];
        DWORD length = 32768;
        const auto sibling = QDir::toNativeSeparators(QCoreApplication::applicationDirPath() +
                                                      "/reword-browser-host.exe");
        if (!peer || !QueryFullProcessImageNameW(peer.get(), 0, image, &length) ||
            sibling.compare(QString::fromWCharArray(image, length), Qt::CaseInsensitive) != 0 ||
            WaitForSingleObject(peer.get(), 0) != WAIT_TIMEOUT || GetForegroundWindow() != target)
            return FALSE;
        if (undoGrabbed_ && !UnregisterHotKey(window_, 2))
            return FALSE;
        undoGrabbed_ = false;
        if (pending_ == "undo")
            pending_.clear();
        undoPeer_ = std::move(peer);
        undoOwner_ = owner;
        undoTarget_ = target;
        undoBrowserPid_ = DWORD(request.browserPid);
        undoUntil_ = now + BrowserUndoLifetimeMs;
        nextUndoRetry_ = 0;
        return TRUE;
    }

    static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM w, LPARAM l) {
        if (message == WM_NCCREATE) {
            auto create = reinterpret_cast<CREATESTRUCTW *>(l);
            SetWindowLongPtrW(window, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto self = reinterpret_cast<WindowsAdapter *>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_COPYDATA && self)
            return self->browserUndo(reinterpret_cast<HWND>(w), reinterpret_cast<const COPYDATASTRUCT *>(l));
        if (message == WM_HOTKEY && self) {
            if (w != 2 || self->undoGrabbed_)
                self->pending_ = w == 1 ? "fix" : w == 2 ? "undo" : "pause";
            return 0;
        }
        return DefWindowProcW(window, message, w, l);
    }
    bool nativeEdit(IUIAutomationElement *element, HWND &window) {
        UIA_HWND handle = 0;
        int pid = 0;
        if (FAILED(element->get_CurrentNativeWindowHandle(&handle)) ||
            FAILED(element->get_CurrentProcessId(&pid)))
            return false;
        window = reinterpret_cast<HWND>(handle);
        if (!window)
            return false;
        DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        if (owner != DWORD(pid))
            return false;
        wchar_t name[256]{};
        if (!GetClassNameW(window, name, 256))
            return false;
        auto className = QString::fromWCharArray(name);
        return className.compare("Edit", Qt::CaseInsensitive) == 0 ||
               className.startsWith("WindowsForms10.EDIT.", Qt::CaseInsensitive);
    }
    bool nativeSnapshot(IUIAutomationElement *element, Field &field) {
        HWND window = nullptr;
        if (!nativeEdit(element, window))
            return false;
        constexpr UINT flags = SMTO_ABORTIFHUNG | SMTO_BLOCK;
        DWORD_PTR length = 0, actual = 0, after = 0;
        if (!SendMessageTimeoutW(window, WM_GETTEXTLENGTH, 0, 0, flags, 200, &length) ||
            length > MaxNativeFieldUtf16Units)
            return false;
        std::vector<wchar_t> buffer(size_t(length) + 1);
        if (!SendMessageTimeoutW(window, WM_GETTEXT, buffer.size(),
                                 reinterpret_cast<LPARAM>(buffer.data()), flags, 200, &actual) ||
            actual != length)
            return false;
        if (!SendMessageTimeoutW(window, WM_GETTEXTLENGTH, 0, 0, flags, 200, &after) ||
            after != actual)
            return false;
        auto text = QString::fromWCharArray(buffer.data(), qsizetype(actual));
        if (!nativeFieldFits(text))
            return false;
        DWORD start = DWORD(-1), end = DWORD(-1);
        DWORD_PTR selection = 0;
        if (!SendMessageTimeoutW(window, EM_GETSEL, reinterpret_cast<WPARAM>(&start),
                                 reinterpret_cast<LPARAM>(&end), flags, 200, &selection) ||
            start > actual || end > actual)
            return false;
        field.text = text;
        field.caret = int(end);
        if (start != end) {
            field.selectionStart = int(std::min(start, end));
            field.selectionEnd = int(std::max(start, end));
        }
        return true;
    }
    bool unlocked() {
        HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        if (!d)
            return false;
        wchar_t name[256]{};
        DWORD length = 0;
        bool ok = GetUserObjectInformationW(d, UOI_NAME, name, sizeof(name), &length);
        CloseDesktop(d);
        return ok && QString::fromWCharArray(name) == "Default";
    }

  public:
    explicit WindowsAdapter(const QString &dataDirectory) {
        com_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
        if (com_)
            CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(&automation_));
        ComPtr<IUIAutomation2> timed;
        if (automation_ && SUCCEEDED(automation_.As(&timed))) {
            timed->put_ConnectionTimeout(500);
            timed->put_TransactionTimeout(500);
        }
        WNDCLASSW cls{};
        cls.lpfnWndProc = windowProc;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = WindowsHotkeyWindowClass;
        RegisterClassW(&cls);
        const auto title = windowsUndoEndpoint(dataDirectory);
        window_ = CreateWindowExW(0, cls.lpszClassName, title.c_str(), 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                  cls.hInstance, this);
    }
    ~WindowsAdapter() override {
        for (int i = 1; i <= 3; ++i)
            UnregisterHotKey(window_, i);
        if (window_)
            DestroyWindow(window_);
        validated_.Reset();
        automation_.Reset();
        if (com_)
            CoUninitialize();
    }
    QString description() const override {
        if (undoKey_ && !undoGrabbed_ && !undoPeer_)
            return "Windows · Undo shortcut unavailable";
        return "Windows · native text fields · Chrome and Chromium use the browser extension";
    }
    bool supportsNativeLiveCorrection(const QString &application) const override {
        return !windowsChromiumExtensionApp(application);
    }
    Field inspect(bool read) override {
        return snapshot(read, nullptr);
    }
    Field readExpected(const Field &expected) override {
        if (expected.app.isEmpty() || expected.id.isEmpty()) {
            validated_.Reset();
            return {};
        }
        return snapshot(true, &expected);
    }
  private:
    Field snapshot(bool read, const Field *expected) {
        validated_.Reset();
        Field f;
        if (!automation_)
            return f;
        ComPtr<IUIAutomationElement> e;
        if (FAILED(automation_->GetFocusedElement(&e)) || !e)
            return f;
        int pid = 0;
        if (FAILED(e->get_CurrentProcessId(&pid)) || pid == int(GetCurrentProcessId()))
            return f;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process)
            return f;
        wchar_t path[32768]{};
        DWORD length = 32768;
        bool pathOK = QueryFullProcessImageNameW(process, 0, path, &length);
        CloseHandle(process);
        if (!pathOK)
            return f;
        f.app = QString::fromWCharArray(path, length);
        SAFEARRAY *runtime = nullptr;
        if (SUCCEEDED(e->GetRuntimeId(&runtime)) && runtime) {
            LONG lo = 0, hi = 0;
            SafeArrayGetLBound(runtime, 1, &lo);
            SafeArrayGetUBound(runtime, 1, &hi);
            f.id = QString::number(pid);
            for (LONG i = lo; i <= hi; ++i) {
                int n = 0;
                SafeArrayGetElement(runtime, &i, &n);
                f.id += ':' + QString::number(n);
            }
            SafeArrayDestroy(runtime);
        }
        if (expected && (f.id != expected->id || f.app != expected->app))
            return {};
        BOOL password = TRUE, enabled = FALSE, focused = FALSE;
        CONTROLTYPEID type = 0;
        if (FAILED(e->get_CurrentIsPassword(&password)) ||
            FAILED(e->get_CurrentIsEnabled(&enabled)) ||
            FAILED(e->get_CurrentHasKeyboardFocus(&focused)) ||
            FAILED(e->get_CurrentControlType(&type)))
            return f;
        f.password = password;
        f.focused = focused;
        f.locked = !unlocked();
        f.known = type == UIA_EditControlTypeId;
        ComPtr<IUIAutomationValuePattern> value;
        BOOL readonly = TRUE;
        if (SUCCEEDED(e->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&value))) && value &&
            SUCCEEDED(value->get_CurrentIsReadOnly(&readonly)))
            f.editable = enabled && !readonly;
        f.plain = f.known && bool(value);
        if (!read || f.password || f.locked || !f.known || !f.focused || !f.editable || !f.plain)
            return f;
        HWND nativeWindow = nullptr;
        if (nativeEdit(e.Get(), nativeWindow)) {
            if (nativeSnapshot(e.Get(), f))
                validated_ = e;
            else
                f.known = false;
            return f;
        }
        ComPtr<IUIAutomationTextPattern> pattern;
        ComPtr<IUIAutomationTextRange> doc;
        if (FAILED(e->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pattern))) || !pattern ||
            FAILED(pattern->get_DocumentRange(&doc))) {
            if (nativeSnapshot(e.Get(), f))
                validated_ = e;
            else
                f.known = false;
            return f;
        }
        BSTR text = nullptr;
        if (FAILED(doc->GetText(MaxNativeFieldUtf16Units + 1, &text))) {
            f.known = false;
            return f;
        }
        f.text = QString::fromWCharArray(text, SysStringLen(text));
        SysFreeString(text);
        if (!nativeFieldFits(f.text)) {
            f.text.clear();
            f.known = false;
            return f;
        }
        ComPtr<IUIAutomationTextRangeArray> selected;
        int n = 0;
        if (FAILED(pattern->GetSelection(&selected)) || !selected ||
            FAILED(selected->get_Length(&n)) || n != 1) {
            f.known = false;
            return f;
        }
        ComPtr<IUIAutomationTextRange> range, prefix;
        selected->GetElement(0, &range);
        doc->Clone(&prefix);
        if (!range || !prefix ||
            FAILED(prefix->MoveEndpointByRange(TextPatternRangeEndpoint_End, range.Get(),
                                               TextPatternRangeEndpoint_Start))) {
            f.known = false;
            return f;
        }
        BSTR before = nullptr, part = nullptr;
        if (FAILED(prefix->GetText(MaxNativeFieldUtf16Units + 1, &before)) ||
            FAILED(range->GetText(MaxNativeFieldUtf16Units + 1, &part))) {
            SysFreeString(before);
            SysFreeString(part);
            f.known = false;
            return f;
        }
        f.caret = int(SysStringLen(before) + SysStringLen(part));
        if (SysStringLen(part) > 0) {
            f.selectionStart = int(SysStringLen(before));
            f.selectionEnd = f.caret;
        }
        SysFreeString(before);
        SysFreeString(part);
        validated_ = e;
        return f;
    }
  public:
    WriteResult replace(const Field &expected, const QString &text, int caret,
                 const WriteAuthorization &authorize) override {
        if (!nativeFieldFits(text) || caret < 0 || caret > text.size())
            return {false, {}, WriteRejection::InvalidRequest};
        if (!authorize || !sameTarget(expected, readExpected(expected)))
            return {};
        auto e = validated_;
        ComPtr<IUIAutomationValuePattern> v;
        BOOL password = TRUE, focused = FALSE;
        if (!e || FAILED(e->get_CurrentIsPassword(&password)) || password ||
            FAILED(e->get_CurrentHasKeyboardFocus(&focused)) || !focused || !unlocked() ||
            FAILED(e->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&v))))
            return {};
        const auto authorizeFresh = [&] {
            const QDeadlineTimer window(WriteAuthorizationBudgetMs, Qt::PreciseTimer);
            return authorize() && !window.hasExpired();
        };
        if (!authorizeFresh() || !sameTarget(expected, readExpected(expected)))
            return {};
        std::unique_ptr<OLECHAR, decltype(&SysFreeString)> replacement(
            SysAllocStringLen(reinterpret_cast<const OLECHAR *>(text.utf16()), UINT(text.size())),
            &SysFreeString);
        if (!replacement || !authorizeFresh())
            return {};
        HRESULT written = v->SetValue(replacement.get());
        replacement.reset();
        if (FAILED(written))
            return {};
        ComPtr<IUIAutomationTextPattern> p;
        ComPtr<IUIAutomationTextRange> r;
        HWND native = nullptr;
        if (nativeEdit(e.Get(), native)) {
            DWORD_PTR ignored = 0;
            SendMessageTimeoutW(native, EM_SETSEL, WPARAM(caret), LPARAM(caret),
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 200, &ignored);
        } else if (SUCCEEDED(e->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&p))) &&
                   SUCCEEDED(p->get_DocumentRange(&r))) {
            r->MoveEndpointByRange(TextPatternRangeEndpoint_End, r.Get(),
                                   TextPatternRangeEndpoint_Start);
            int moved = 0;
            r->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character,
                                  text.left(caret).toUcs4().size(), &moved);
            r->Select();
        }
        return {true, readExpected(expected)};
    }
    bool shortcuts(const QString &fix, const QString &undo, const QString &pause) override {
        if (!window_)
            return false;
        for (int i = 1; i <= 3; ++i)
            UnregisterHotKey(window_, i);
        undoGrabbed_ = false;
        undoKey_ = 0;
        int id = 0;
        for (auto s : {fix, undo, pause}) {
            ++id;
            QKeySequence seq(s);
            if (seq.count() != 1)
                return false;
            auto k = seq[0];
            UINT mods = MOD_NOREPEAT;
            auto m = k.keyboardModifiers();
            if (m & Qt::ControlModifier)
                mods |= MOD_CONTROL;
            if (m & Qt::AltModifier)
                mods |= MOD_ALT;
            if (m & Qt::ShiftModifier)
                mods |= MOD_SHIFT;
            if (m & Qt::MetaModifier)
                mods |= MOD_WIN;
            if (k.key() < Qt::Key_A || k.key() > Qt::Key_Z ||
                !RegisterHotKey(window_, id, mods, UINT(k.key()))) {
                for (int i = 1; i <= 3; ++i)
                    UnregisterHotKey(window_, i);
                undoGrabbed_ = false;
                undoKey_ = 0;
                return false;
            }
            if (id == 2) {
                undoModifiers_ = mods;
                undoKey_ = UINT(k.key());
                undoGrabbed_ = true;
            }
        }
        if (undoPeer_ && undoGrabbed_ && UnregisterHotKey(window_, 2))
            undoGrabbed_ = false;
        updateUndoGrab();
        return true;
    }
    QString takeAction() override {
        updateUndoGrab();
        auto result = pending_;
        pending_.clear();
        return result;
    }
};
std::unique_ptr<Adapter> createAdapter(const QString &dataDirectory) {
    return std::make_unique<WindowsAdapter>(dataDirectory);
}
} // namespace reword
