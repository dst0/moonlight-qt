#pragma once

#include <QObject>

class ComputerManager;
class NvComputer;
class QTimer;

class ComputerSeeker : public QObject
{
    Q_OBJECT
public:
    // exactUuidOnly (stream windows): computerName is a UUID; only the saved host with exactly
    // that UUID matches, nothing is added or looked up, and an unknown UUID fails at once.
    explicit ComputerSeeker(ComputerManager *manager, QString computerName, QObject *parent = nullptr,
                            bool exactUuidOnly = false);

    void start(int timeout);

signals:
    void computerFound(NvComputer *computer);
    void errorTimeout();

private slots:
    void onComputerUpdated(NvComputer *computer);
    void onTimeout();

private:
    bool matchComputer(NvComputer *computer) const;
    NvComputer* findMatchingComputer() const;
    bool isOnline(NvComputer *computer) const;

private:
    ComputerManager *m_ComputerManager;
    QString m_ComputerName;
    bool m_ExactUuidOnly;
    QTimer *m_TimeoutTimer;
};
