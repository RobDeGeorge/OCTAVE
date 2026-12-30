// The watchdog thread waits 2 s between pings; stop() used to sit out what was
// left of that, on the GUI thread, at every exit.

#include <QElapsedTimer>
#include <QRegularExpression>
#include <QTest>

#include "util/uiwatchdog.h"

class TstUiWatchdog : public QObject
{
    Q_OBJECT

private slots:
    void stopDoesNotWaitForThePing()
    {
        UiWatchdog dog(nullptr, 1900);
        dog.start();
        QTest::qWait(100);   // the thread is in its wait
        QElapsedTimer t;
        t.start();
        dog.stop();
        QVERIFY2(t.elapsed() < 1000, qPrintable(QString::number(t.elapsed())));
    }

    // The wait still ends by itself: a blocked GUI thread is reported
    void aStallIsStillReported()
    {
        UiWatchdog dog(nullptr, 20, 100, 60000, 0);
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("UI thread blocked for .*"));
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("UI thread responsive again after .*"));
        dog.start();
        QTest::qWait(60);
        QTest::qSleep(400);
        QTest::qWait(300);
        dog.stop();
    }
};

QTEST_GUILESS_MAIN(TstUiWatchdog)
#include "tst_uiwatchdog.moc"
