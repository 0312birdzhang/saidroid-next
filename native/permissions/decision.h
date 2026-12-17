#ifndef SAILDROID_PERMISSION_DECISION_H
#define SAILDROID_PERMISSION_DECISION_H

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <cstdio>
#include <functional>

class Decision : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool daemonMode READ daemonMode CONSTANT)
public:
    explicit Decision(bool daemonMode = false, QObject *parent = nullptr)
        : QObject(parent), m_daemonMode(daemonMode) {}

    bool daemonMode() const { return m_daemonMode; }
    void setStdinCallback(std::function<void()> cb) { m_onStdin = std::move(cb); }

    Q_INVOKABLE void finish(bool allowed) { finishResult(allowed ? 0 : 1); }

    Q_INVOKABLE void finishResult(int exitCode) {
        if (!m_daemonMode) {
            QCoreApplication::exit(exitCode);
        }
    }

    Q_INVOKABLE void reportShown(int requestId) {
        if (!m_daemonMode || requestId <= 0) return;
        QJsonObject msg;
        msg.insert(QStringLiteral("shown"), requestId);
        const QByteArray line = QJsonDocument(msg).toJson(QJsonDocument::Compact) + '\n';
        (void)std::fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stdout);
        std::fflush(stdout);
    }

    Q_INVOKABLE void reportResult(int requestId, int exitCode) {
        if (!m_daemonMode) {
            QCoreApplication::exit(exitCode);
            return;
        }
        if (requestId <= 0) return;
        QJsonObject msg;
        msg.insert(QStringLiteral("id"), requestId);
        msg.insert(QStringLiteral("code"), exitCode);
        const QByteArray line = QJsonDocument(msg).toJson(QJsonDocument::Compact) + '\n';
        (void)std::fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stdout);
        std::fflush(stdout);
    }

    void requestPrompt(int requestId, const QString &title, const QString &description,
                       const QString &icon) {
        Q_EMIT promptRequested(requestId, title, description, icon);
    }

    void cancelPrompt(int requestId) {
        Q_EMIT promptCanceled(requestId);
    }

public Q_SLOTS:
    void onStdinReady(int) {
        if (m_onStdin) m_onStdin();
    }

Q_SIGNALS:
    void promptRequested(int requestId, const QString &title, const QString &description,
                         const QString &icon);
    void promptCanceled(int requestId);

private:
    bool m_daemonMode = false;
    std::function<void()> m_onStdin;
};

#endif
