#include "service.h"
#include <QFileInfo>
#include <QRegularExpression>
#include <QtConcurrent>
#include <QDeadlineTimer>
#include <QScopeGuard>
#include <QElapsedTimer>
#include <cstdio>
namespace reword {
namespace {
bool confirmedEdit(const Field &target, const Field &observed, const QString &text, int caret) {
    return observed.id == target.id && observed.app == target.app && observed.text == text &&
           observed.caret == caret && observed.selectionStart < 0 && observed.selectionEnd < 0;
}
}
void Service::clearJobTarget() {
    nativeJob_ = false;
    nativeJobApp_.clear();
    nativeJobField_.clear();
}
void Service::cancelNativeJob() {
    if (jobRunning_ && nativeJob_ && !cancel_.load())
        cancel();
}
void Service::traceRetry(int reason, qint64 observedAt) const {
    if (!qEnvironmentVariableIsSet("REWORD_RETRY_DIAGNOSTICS"))
        return;
    QElapsedTimer clock;
    clock.start();
    std::fprintf(stderr, "RTRY %lld %d %d\n",
                 static_cast<long long>(observedAt < 0 ? clock.msecsSinceReference() : observedAt),
                 reason, retryStart_);
    std::fflush(stderr);
}
int Service::observationFailureReason(const Field &expected, int reason) {
    if (reason != 10 || !qEnvironmentVariableIsSet("REWORD_RETRY_DIAGNOSTICS"))
        return reason;
    // Metadata only; this classification never authorizes a text read/edit.
    auto metadata = adapter_->inspect(false);
    const bool focused = metadata.focused;
    metadata.focused = true;
    if (metadata.id == expected.id && metadata.app == expected.app &&
        fieldAllowed(metadata, store_->nativePolicy(metadata.app), ReadPurpose::Live))
        return focused ? 14 : 13;
    return reason;
}
void Service::resetRetry(int reason) {
    if (retryStart_ >= 0)
        traceRetry(reason);
    retry_.reset();
    retryStart_ = -1;
    retryPrefix_.clear();
    retryWord_.clear();
}
void Service::resetObservation(int reason) {
    previous_ = {};
    undoAfter_ = {};
    undoBefore_.clear();
    undoCaret_ = 0;
    undoPassage_ = false;
    resetRetry(reason);
}
void Service::start() {
    try {
        store_ = std::make_unique<Store>(directory_);
        engine_ = std::make_unique<Engine>();
        if (!adapter_)
            adapter_ = createAdapter(directory_);
        wayland_ = qEnvironmentVariable("XDG_SESSION_TYPE") == "wayland";
        timer_ = new QTimer(this);
        connect(timer_, &QTimer::timeout, this, &Service::tick);
        timer_->start(20);
    } catch (...) {
        emit message("Native integration could not start. Use the writing workspace.");
    }
}
void Service::stop() {
    const bool wasRunning = jobRunning_;
    cancel();
    if (job_) {
        job_->disconnect(this);
        job_->waitForFinished();
        delete job_;
        job_ = nullptr;
    }
    jobLock_.reset();
    jobRunning_ = false;
    clearJobTarget();
    if (timer_)
        timer_->stop();
    resetObservation();
    adapter_.reset();
    passageEngine_.reset();
    engine_.reset();
    store_.reset();
    shortcutSettings_.clear();
    workingShortcuts_.clear();
    shortcutsHealthy_ = false;
    shortcutRevision_ = -1;
    if (wasRunning)
        emit operationActive(false);
}
Field Service::permitted(const Field *expected, ReadPurpose purpose, bool *metadataOnly,
                         const std::optional<Field> &metadata) {
    if (purpose == ReadPurpose::Live && !metadata)
        traceRetry(55);
    auto f = metadata ? *metadata : adapter_->inspect(false);
    if (purpose == ReadPurpose::Live)
        traceRetry(56);
    if (f.app.isEmpty())
        return {};
    if (expected && (f.id != expected->id || f.app != expected->app))
        return {};
    auto policy = store_->nativePolicy(f.app);
    if (!policy.discovered) {
        store_->discover(f.app, QFileInfo(f.app).fileName(), restrictedApp(f.app));
        policy = store_->nativePolicy(f.app);
    }
    if (policy.mode == ApplicationMode::Disabled &&
        (lastAsk_ != f.app || askDate_ != QDate::currentDate()) && store_->shouldAsk(f.app)) {
        lastAsk_ = f.app;
        askDate_ = QDate::currentDate();
        emit application(f.app, QFileInfo(f.app).fileName());
        policy = store_->nativePolicy(f.app);
    }
    if (!fieldAllowed(f, policy, ReadPurpose::Explicit))
        return {};
    if (purpose == ReadPurpose::Live &&
        (policy.mode == ApplicationMode::ShortcutOnly || wayland_ ||
         !adapter_->supportsNativeLiveCorrection(f.app))) {
        if (!metadataOnly)
            return {};
        *metadataOnly = true;
        return f;
    }
    if (purpose == ReadPurpose::Live)
        traceRetry(57);
    auto read = adapter_->readExpected(f);
    if (read.id != f.id || read.app != f.app ||
        !fieldAllowed(read, store_->nativePolicy(f.app), purpose))
        return {};
    if (purpose == ReadPurpose::Live)
        traceRetry(58);
    return read;
}
bool Service::fieldAllowed(const Field &field, const NativePolicy &policy, ReadPurpose purpose) {
    const bool allowed = purpose == ReadPurpose::Live ? policy.mode == ApplicationMode::Automatic
                                                      : policy.mode != ApplicationMode::Disabled;
    const Access access{allowed, browserApp(field.app), policy.paused};
    Options options;
    options.browsers = policy.browsers;
    return safe(field, access, options);
}
bool Service::policyCurrent(const Field &field, qint64 revision, quint64 cancellation,
                            ReadPurpose purpose) {
    if (purpose == ReadPurpose::Live && !adapter_->supportsNativeLiveCorrection(field.app))
        return false;
    const auto policy = store_->nativePolicy(field.app);
    return fieldAllowed(field, policy, purpose) && revision == policy.revision &&
           cancellation == cancellationRevision_.load();
}
bool Service::handleNativeAction(const QString &name) {
    if (name.isEmpty())
        return false;
    if (name != "pending") {
        action(name);
        return true;
    }
    auto field = adapter_->inspect(false);
    // A passive shortcut grab can temporarily unset only the focus state.
    // Preserve Undo across that interval, but never read text. All other
    // policy and identity boundaries still erase observation.
    field.focused = true;
    const bool permittedField =
        fieldAllowed(field, store_->nativePolicy(field.app), ReadPurpose::Explicit);
    if (jobRunning_ && nativeJob_ &&
        (!permittedField || field.app != nativeJobApp_ || field.id != nativeJobField_))
        cancelNativeJob();
    const auto &anchor = previous_.id.isEmpty() ? undoAfter_ : previous_;
    if (!permittedField || field.id != anchor.id || field.app != anchor.app)
        resetObservation(4);
    return true;
}
void Service::tick() {
    if (!adapter_ || !store_)
        return;
    try {
        const auto [settings, revision] = store_->pollShortcutSettings();
        if (settings != shortcutSettings_ ||
            (!wayland_ && !shortcutsHealthy_ && revision != shortcutRevision_)) {
            bool hadAttempt = !shortcutSettings_.isEmpty();
            // Exceptions or newer settings must leave this attempt eligible for retry.
            shortcutSettings_.clear();
            shortcutRevision_ = revision;
            shortcutsHealthy_ = false;
            bool ok = adapter_->shortcuts(settings[0], settings[1], settings[2]);
            shortcutsHealthy_ = ok;
            if (ok) {
                workingShortcuts_ = settings;
                shortcutSettings_ = settings;
            } else if (!workingShortcuts_.isEmpty()) {
                bool restored = adapter_->shortcuts(workingShortcuts_[0], workingShortcuts_[1],
                                                    workingShortcuts_[2]);
                shortcutsHealthy_ = restored;
                if (store_->restoreShortcuts(settings, revision, workingShortcuts_)) {
                    shortcutSettings_ = workingShortcuts_;
                    shortcutRevision_ = revision + 1;
                    cancel();
                    emit message(
                        restored ? "This shortcut set is unavailable or already in use. Previous "
                                   "shortcuts were restored."
                                 : "This shortcut set could not be registered. Previous settings "
                                   "were restored, but global shortcuts are unavailable.");
                }
                // A newer edit survives the compare-and-set and is checked next tick.
                ok = restored;
            } else {
                shortcutSettings_ = settings;
                if (hadAttempt && !wayland_)
                    emit message(
                        "Global shortcuts are unavailable in this environment or already in use.");
            }
            shortcutsHealthy_ = ok;
            lastDescription_ = adapter_->description();
            emit state(lastDescription_, ok);
        }
        auto now = QDateTime::currentMSecsSinceEpoch();
        if (now - platformPoll_ >= 1000) {
            platformPoll_ = now;
            auto description = adapter_->description();
            if (description != lastDescription_) {
                lastDescription_ = description;
                emit state(description, shortcutsHealthy_);
            }
        }
        QElapsedTimer pollStarted;
        pollStarted.start();
        const auto update = adapter_->poll();
        if (handleNativeAction(update.action) || !update.changed)
            return;
        if (update.metadata)
            traceRetry(55, pollStarted.msecsSinceReference());
        Field jobTarget;
        jobTarget.app = nativeJobApp_;
        jobTarget.id = nativeJobField_;
        bool metadataOnly = false;
        auto f = permitted(jobRunning_ && nativeJob_ ? &jobTarget : nullptr,
                           ReadPurpose::Live, &metadataOnly, update.metadata);
        if (f.id.isEmpty()) {
            // The grab may have begun after the first shortcut poll, while
            // the provider was answering. Check before discarding Undo.
            if (!undoBefore_.isEmpty() && handleNativeAction(adapter_->takeAction()))
                return;
            cancelNativeJob();
            resetObservation(5);
            return;
        }
        if (metadataOnly) {
            if (!undoPassage_ || f.id != undoAfter_.id || f.app != undoAfter_.app)
                resetObservation(6);
            else {
                previous_ = {};
                resetRetry();
            }
            return;
        }
        if (f.id != previous_.id || f.app != previous_.app) {
            resetObservation(6);
            previous_ = f;
            return;
        }
        if (f.text == previous_.text && f.caret != previous_.caret) {
            // Native APIs read text and caret separately. Confirm a caret-only
            // change before erasing retry state: deletion may have completed
            // between those reads. Reapply field and privacy guards as usual.
            f = permitted(&f, ReadPurpose::Live);
            if (f.id.isEmpty()) {
                if (!undoBefore_.isEmpty() && handleNativeAction(adapter_->takeAction()))
                    return;
                cancelNativeJob();
                resetObservation(5);
                return;
            }
        }
        if (f.text == previous_.text) {
            if (f.caret != previous_.caret)
                resetRetry(7);
            previous_ = f;
            return;
        }
        auto old = previous_;
        previous_ = f;
        if (retryStart_ >= 0) {
            static const QRegularExpression continued(R"([\s.,!?،؛؟]+[^\s.,!?،؛؟])");
            if (f.caret < retryStart_ || f.text.left(retryStart_) != retryPrefix_ ||
                continued.match(f.text.mid(retryStart_, f.caret - retryStart_)).hasMatch()) {
                resetRetry(8);
            }
        }
        if (jobRunning_)
            return;
        if (wayland_ || f.caret <= 0 || f.selectionStart >= 0)
            return;
        if (f.text.size() < old.text.size())
            return; // Deleting a correction keeps its retry session.
        if (f.caret > f.text.size())
            return;
        const auto completed = completedWords(old, f);
        if (completed.isEmpty())
            return;
        traceRetry(59);
        const auto cancellation = cancellationRevision_.load();
        const auto operationRevision = store_->value("configRevision", 0).toLongLong();
        auto o = store_->options();
        o.abbreviations = false;
        engine_->setPersonal(store_->words(), store_->replacements());
        int offset = 0;
        for (const auto &word : completed) {
            int start = word.start + offset;
            const auto &token = word.token;
            auto correct = engine_->word(token, o, f.text.left(start).right(128));
            if (correct == token) {
                if (retryStart_ == start && token != retryWord_) {
                    resetRetry(9);
                }
                continue;
            }
            auto savedRetry = retry_;
            retryStart_ = start;
            retryPrefix_ = f.text.left(start);
            retryWord_ = token;
            const bool correctNow = retry_.shouldCorrect(f.id, start, token,
                                                        QDateTime::currentMSecsSinceEpoch());
            traceRetry(correctNow ? 1 : 2);
            if (!correctNow)
                continue;
            QString updated = f.text;
            updated.replace(start, token.size(), correct);
            int caret = f.caret + correct.size() - token.size();
            if (!policyCurrent(f, operationRevision, cancellation, ReadPurpose::Live)) {
                traceRetry(16);
                retry_ = savedRetry;
                break;
            }
            bool denied = false;
            const auto edit = adapter_->replace(f, updated, caret, [&] {
                denied = !policyCurrent(f, operationRevision, cancellation, ReadPurpose::Live);
                return !denied;
            });
            if (!edit.accepted) {
                if (edit.rejection != WriteRejection::None)
                    traceRetry(int(edit.rejection));
                traceRetry(denied ? 16 : 17);
                retry_ = savedRetry;
                break;
            }
            const auto &after = edit.after;
            if (after.id == f.id && after.app == f.app && after.selectionStart < 0 &&
                after.selectionEnd < 0 && after.caret >= start && after.caret < caret &&
                after.text == updated.left(after.caret) + updated.mid(caret) &&
                policyCurrent(after, operationRevision, cancellation, ReadPurpose::Live)) {
                // The provider accepted the edit and the word was then shortened.
                // Keep the retry decision, but never retain stale Undo or
                // overwrite the user's newer text to finish confirmation.
                traceRetry(11);
                undoAfter_ = {};
                undoBefore_.clear();
                undoCaret_ = 0;
                undoPassage_ = false;
                previous_ = after;
                break;
            }
            if (!confirmedEdit(f, after, updated, caret)) {
                int reason = after.id != f.id || after.app != f.app ? 10
                             : after.text != updated ? 11 : 12;
                resetObservation(observationFailureReason(f, reason));
                break;
            }
            if (!policyCurrent(after, operationRevision, cancellation, ReadPurpose::Live)) {
                resetObservation(16);
                break;
            }
            undoPassage_ = false;
            undoBefore_ = f.text;
            undoCaret_ = f.caret;
            undoAfter_ = after;
            previous_ = undoAfter_;
            if (store_->count(token, correct, o))
                emit statisticsChanged();
            if (o.notifications)
                emit corrected(token, correct);
            f = undoAfter_;
            offset += correct.size() - token.size();
        }

    } catch (...) {
        cancelNativeJob();
        resetObservation();
        emit state(lastDescription_, shortcutsHealthy_);
        emit message("An integration operation failed safely. No further edit was attempted.");
    }
}
void Service::runText(QString input, bool native, Field field) {
    if (jobRunning_) {
        if (native) {
            traceRetry(30);
            emit message("A correction is already running.");
        } else
            emit result(input, input, "A correction is already running.", false);
        return;
    }
    if (!store_) {
        if (native)
            traceRetry(30);
        emit result(input, input, "Correction engine is unavailable.", native);
        return;
    }
    if (store_->paused()) {
        if (native)
            traceRetry(25);
        emit result(input, input, "Reword is paused.", native);
        return;
    }
    const QDeadlineTimer deadline(10000);
    auto operationLock = std::make_unique<QLockFile>(directory_ + "/operation.lock");
    operationLock->setStaleLockTime(15000);
    if (!operationLock->tryLock(0)) {
        if (native)
            traceRetry(30);
        emit result(input, input, "Another correction is already running.", native);
        return;
    }
    jobLock_ = std::move(operationLock);
    jobRunning_ = true;
    nativeJob_ = native;
    nativeJobApp_ = native ? field.app : QString{};
    nativeJobField_ = native ? field.id : QString{};
    const auto cancellation = cancellationRevision_.load();
    const auto revision = store_->value("configRevision", 0).toLongLong();
    auto options = store_->options();
    auto words = store_->words();
    auto replacements = store_->replacements();
    job_ = new QFutureWatcher<Change>(this);
    connect(
        job_, &QFutureWatcher<Change>::finished, this,
        [this, input, native, field, revision, cancellation, deadline] {
            // All result/message/exception exits publish completion, after the
            // operation lock is released. A rejected competing request is not
            // a completion of the accepted job.
            auto activity = qScopeGuard([this] { emit operationActive(false); });
            auto operationLock = std::move(jobLock_);
            auto completed = job_;
            job_ = nullptr;
            jobRunning_ = false;
            clearJobTarget();
            completed->deleteLater();
            try {
                auto change = completed->result();
                if (cancel_.load() || cancellation != cancellationRevision_.load() ||
                    store_->paused() || revision != store_->value("configRevision", 0).toLongLong())
                    change.error = "Cancelled or settings changed. Nothing was replaced.";
                if (deadline.hasExpired())
                    change.error = "Operation timed out. Nothing was replaced.";
                if (!change.error.isEmpty()) {
                    if (native)
                        traceRetry(25);
                    emit result(input, input, change.error, native);
                    return;
                }
                if (!native) {
                    emit result(input, change.corrected, {}, false);
                    return;
                }
                if (!change.changed) {
                    traceRetry(25);
                    emit message("No confident corrections found.");
                    return;
                }
                try {
                    auto current = permitted(&field);
                    if (!sameTarget(field, current)) {
                        traceRetry(26);
                        emit message("The selection changed. Nothing was replaced.");
                        return;
                    }
                    QString updated = field.text;
                    updated.replace(field.selectionStart, field.selectionEnd - field.selectionStart,
                                    change.corrected);
                    if (!nativeFieldFits(updated)) {
                        traceRetry(25);
                        emit message("The corrected field would exceed its size limit. Nothing was replaced.");
                        return;
                    }
                    const auto authorize = [&] {
                        return !deadline.hasExpired() && policyCurrent(current, revision, cancellation) &&
                               !deadline.hasExpired();
                    };
                    if (!authorize()) {
                        traceRetry(25);
                        emit message(deadline.hasExpired()
                                         ? "Operation timed out. Nothing was replaced."
                                         : "Cancelled or settings changed. Nothing was replaced.");
                        return;
                    }
                    // Retain the requested original before attempting a write:
                    // a provider can reject confirmation after changing text.
                    emit passageRecoveryAvailable(input, change.corrected);
                    // Signal delivery may synchronously revoke this operation.
                    if (!authorize()) {
                        traceRetry(25);
                        resetObservation();
                        emit message(deadline.hasExpired()
                                         ? "Operation timed out. Nothing was replaced."
                                         : "Cancelled or settings changed. Nothing was replaced.");
                        return;
                    }
                    const int caret = field.selectionStart + change.corrected.size();
                    const auto edit = adapter_->replace(field, updated, caret, authorize);
                    if (!edit.accepted) {
                        if (edit.rejection != WriteRejection::None)
                            traceRetry(int(edit.rejection));
                        traceRetry(27);
                        resetObservation();
                        emit message(
                            "Replacement was not confirmed. Check the text; its original is "
                            "available in session recovery.");
                        return;
                    }
                    const auto &after = edit.after;
                    if (!confirmedEdit(field, after, updated, caret) ||
                        !policyCurrent(after, revision, cancellation)) {
                        traceRetry(28);
                        resetObservation();
                        emit message("The field changed after correction. Copy the original from "
                                     "session recovery; Undo is unavailable.");
                        return;
                    }
                    undoPassage_ = true;
                    undoBefore_ = field.text;
                    undoCaret_ = field.caret;
                    undoAfter_ = after;
                    previous_ = undoAfter_;
                    store_->history(input, change.corrected, store_->options());
                    traceRetry(29);
                    emit result(input, change.corrected, {}, true);
                } catch (...) {
                    traceRetry(31);
                    resetObservation();
                    emit message("The operation stopped. Check the application's text before continuing.");
                }
            } catch (...) {
                if (native)
                    traceRetry(31);
                emit result(input, input, "Local storage is unavailable. The operation stopped.",
                            native);
            }
        });
    job_->setFuture(QtConcurrent::run([this, input, options, words, replacements, cancellation,
                                      deadline] {
        try {
            if (cancel_.load() || cancellation != cancellationRevision_.load())
                return Change{input, input, false, "Operation cancelled. Nothing was replaced."};
            if (deadline.hasExpired())
                return Change{input, input, false, "Operation timed out. Nothing was replaced."};
            if (!passageEngine_)
                passageEngine_ = std::make_unique<Engine>();
            passageEngine_->setPersonal(words, replacements);
            return passageEngine_->text(input, options, &cancel_, deadline.remainingTime());
        } catch (...) {
            passageEngine_.reset();
            return Change{input, input, false, "Correction failed. The original is unchanged."};
        }
    }));
    if (native)
        traceRetry(32);
    emit operationActive(true);
}
void Service::processText(QString input) {
    try {
        runText(input, false);
    } catch (...) {
        jobRunning_ = false;
        clearJobTarget();
        jobLock_.reset();
        emit result(input, input, "Correction could not start. Check local storage access.", false);
    }
}
void Service::fixSelection() {
    traceRetry(23);
    if (jobRunning_) {
        traceRetry(30);
        emit message("A correction is already running.");
        return;
    }
    cancel_.store(false);
    auto field = permitted();
    if (field.id.isEmpty() || field.selectionStart < 0 ||
        field.selectionEnd <= field.selectionStart) {
        traceRetry(24);
        emit message("No supported, permitted text selection. Use the writing workspace instead.");
        return;
    }
    runText(field.text.mid(field.selectionStart, field.selectionEnd - field.selectionStart), true,
            field);
}
void Service::undo() {
    traceRetry(18);
    const auto cancellation = cancellationRevision_.load();
    const auto revision = store_->value("configRevision", 0).toLongLong();
    const auto purpose = undoPassage_ ? ReadPurpose::Explicit : ReadPurpose::Live;
    auto f = undoBefore_.isEmpty() ? Field{} : permitted(&undoAfter_, purpose);
    if (undoBefore_.isEmpty() || !sameTarget(undoAfter_, f)) {
        traceRetry(undoBefore_.isEmpty() ? 15 : observationFailureReason(undoAfter_,
            f.id != undoAfter_.id || f.app != undoAfter_.app ? 10
            : f.text != undoAfter_.text ? 11 : 12));
        emit message(undoPassage_ ? "Undo is no longer safe. Copy the latest passage original from "
                                    "session recovery in Reword."
                                  : "Undo is no longer safe. Nothing was replaced.");
        return;
    }
    if (!policyCurrent(f, revision, cancellation, purpose)) {
        traceRetry(19);
        emit message("Cancelled or settings changed. Nothing was replaced.");
        return;
    }
    const auto edit = adapter_->replace(
        f, undoBefore_, undoCaret_, [&] { return policyCurrent(f, revision, cancellation, purpose); });
    if (!edit.accepted) {
        if (edit.rejection != WriteRejection::None)
            traceRetry(int(edit.rejection));
        traceRetry(20);
        emit message("Undo was not confirmed. Check the application's text.");
        return;
    }
    const auto &after = edit.after;
    if (!confirmedEdit(f, after, undoBefore_, undoCaret_) ||
        !policyCurrent(after, revision, cancellation, purpose)) {
        if (after.id != f.id || after.app != f.app)
            traceRetry(50);
        else if (after.text != undoBefore_)
            traceRetry(51);
        else if (after.caret != undoCaret_ || after.selectionStart >= 0 || after.selectionEnd >= 0)
            traceRetry(52);
        else
            traceRetry(53);
        traceRetry(21);
        resetObservation();
        emit message("The field changed after Undo. Check the application's text.");
        return;
    }
    previous_ = after;
    undoBefore_.clear();
    undoAfter_ = {};
    traceRetry(22);
    emit message("Correction restored.");
}
void Service::action(QString name) {
    try {
        if (!adapter_ || !store_)
            return;
        if (name == "fix") {
            try {
                fixSelection();
            } catch (...) {
                traceRetry(31);
                throw;
            }
        }
        else if (name == "undo")
            undo();
        else if (name == "pause") {
            store_->pause(store_->paused() ? 0 : -1);
            if (store_->paused())
                cancel();
            resetObservation();
            emit message(store_->paused() ? "Reword paused." : "Reword resumed.");
        }
    } catch (...) {
        cancelNativeJob();
        resetObservation();
        if (!job_) {
            jobRunning_ = false;
            clearJobTarget();
            jobLock_.reset();
        }
        emit message("The operation stopped safely.");
    }
}
} // namespace reword
