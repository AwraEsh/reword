#include "wire.h"
#include <QCoreApplication>
#include <QProcess>
#include <QJsonDocument>
#include <QElapsedTimer>
namespace reword {
class LinuxProxy final : public Adapter {
    QProcess child_;
    QByteArray pending_;
    bool healthy_ = false;
    QJsonObject request(QJsonObject input, const WriteAuthorization &authorize = {}) {
        if (!healthy_)
            return {};
        auto bytes = QJsonDocument(input).toJson(QJsonDocument::Compact) + '\n';
        if (bytes.size() > NativeFrameMaxBytes) {
            healthy_ = false;
            child_.kill();
            return {};
        }
        if (child_.write(bytes) != bytes.size()) {
            healthy_ = false;
            return {};
        }
        QElapsedTimer time;
        time.start();
        int challenges = 0;
        while (time.elapsed() < NativeRequestTimeoutMs) {
            pending_ += child_.readAllStandardOutput();
            if (pending_.size() > NativeFrameMaxBytes)
                break;
            auto end = pending_.indexOf('\n');
            if (end >= 0) {
                auto frame = pending_.left(end);
                pending_.remove(0, end + 1);
                QJsonParseError error;
                auto doc = QJsonDocument::fromJson(frame, &error);
                if (error.error != QJsonParseError::NoError || !doc.isObject())
                    break;
                const auto response = doc.object();
                if (!response.contains("authorize"))
                    return response;
                if (!authorize || challenges == NativeWriteChecks || !response["authorize"].toBool())
                    break;
                ++challenges;
                bool allowed = false;
                try {
                    allowed = authorize();
                } catch (...) {
                    // Storage failure must deny the pending write.
                }
                if (time.elapsed() >= NativeRequestTimeoutMs)
                    break;
                const char reply = allowed ? '1' : '0';
                if (child_.write(&reply, 1) != 1)
                    break;
                continue;
            }
            if (child_.state() != QProcess::Running)
                break;
            child_.waitForReadyRead(50);
        }
        healthy_ = false;
        pending_.clear();
        child_.kill();
        return {};
    }

  public:
    LinuxProxy() {
        child_.setProgram(QCoreApplication::applicationDirPath() + "/reword-native-helper");
        child_.setStandardErrorFile(
            QProcess::nullDevice()); // Native libraries must not log user text.
        child_.start();
        healthy_ = child_.waitForStarted(2000);
    }
    ~LinuxProxy() override {
        child_.closeWriteChannel();
        if (!child_.waitForFinished(500)) {
            child_.terminate();
            if (!child_.waitForFinished(500)) {
                child_.kill();
                child_.waitForFinished(500);
            }
        }
    }
    Field inspect(bool text) override {
        auto metadata = decodeField(request({{"operation", "inspect"}})["field"].toObject());
        return text ? readExpected(metadata) : metadata;
    }
    Field readExpected(const Field &expected) override {
        if (expected.app.isEmpty() || expected.id.isEmpty())
            return {};
        return decodeField(request({{"operation", "read"},
                                    {"app", expected.app},
                                    {"id", expected.id}})["field"].toObject());
    }
    AdapterPoll poll() override {
        const auto response = request({{"operation", "poll"}});
        AdapterPoll update{response["action"].toString(), response["changed"].toBool(),
                           std::nullopt};
        if (update.changed && update.action.isEmpty() && response["metadata"].isObject())
            update.metadata = decodeField(response["metadata"].toObject());
        return update;
    }
    InputMethodTarget inputMethodTarget() override {
        const auto target = request({{"operation", "input-method-target"}});
        return {target["app"].toString(), target["field"].toString(),
                quint32(target["window"].toInteger())};
    }
    WriteResult replace(const Field &expected, const QString &text, int caret,
                        const WriteAuthorization &authorize) override {
        if (!authorize)
            return {};
        int grants = 0;
        const auto recheck = [&] {
            if (!authorize())
                return false;
            ++grants;
            return true;
        };
        const auto response = request({{"operation", "replace-observed"},
                                       {"expected", encodeField(expected)},
                                       {"text", text},
                                       {"caret", caret}},
                                      recheck);
        if (response.isEmpty())
            return {false, {}, WriteRejection::RequestFailed};
        if (!response["accepted"].toBool()) {
            const int code = response["rejection"].toInt();
            if ((code >= int(WriteRejection::InvalidRequest) &&
                 code <= int(WriteRejection::ProviderRejected)) ||
                code == int(WriteRejection::FinalAuthorizationExpired))
                return {false, {}, WriteRejection(code)};
            if (grants != NativeWriteChecks)
                return {false, {}, WriteRejection::AuthorizationIncomplete};
            return {};
        }
        if (grants != NativeWriteChecks)
            return {false, {}, WriteRejection::AuthorizationIncomplete};
        return {true, decodeField(response["after"].toObject())};
    }
    QString description() const override {
        auto description = healthy_ ? const_cast<LinuxProxy *>(this)
                                          ->request({{"operation", "description"}})["description"]
                                          .toString()
                                    : QString{};
        return description.isEmpty() ? "Native helper unavailable · writing workspace only"
                                     : description;
    }
    bool shortcuts(const QString &fix, const QString &undo, const QString &pause) override {
        return request({{"operation", "shortcuts"},
                        {"fix", fix},
                        {"undo", undo},
                        {"pause", pause}})["ok"]
            .toBool();
    }
    QString takeAction() override {
        return request({{"operation", "action"}})["action"].toString();
    }
};
std::unique_ptr<Adapter> createAdapter(const QString &) {
    return std::make_unique<LinuxProxy>();
}
} // namespace reword
