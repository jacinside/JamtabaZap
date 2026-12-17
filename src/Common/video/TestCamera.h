// Copyright (c) 2026 Javier Cordero
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef TEST_CAMERA_H
#define TEST_CAMERA_H

#include <QAbstractVideoSurface>
#include <QImage>
#include <QPainter>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>
#include <QVector>

// Automation: a camera that isn't there, for machines without one and to choose what it gives. The env
// JT_TEST_CAMERA=1280x720@30 turns it on, and the test command "testcamera 1920x1080@60" changes it.
// Its frames go where a real camera's do, so they're converted, previewed and fitted like those.
//
// The picture: colour bars, a bar that crosses it in two seconds and, along the top, the frame's number
// in 16 black or white cells, the highest bit first, for a receiver to know which frames arrived.
class TestCamera : public QObject
{
public:
    explicit TestCamera(QObject *parent) : QObject(parent)
    {
        timer.setTimerType(Qt::PreciseTimer);
        connect(&timer, &QTimer::timeout, this, [this]() { shoot(); });
        setMode(qEnvironmentVariable("JT_TEST_CAMERA"));
    }

    static bool enabled()
    {
        static const bool on = qEnvironmentVariableIsSet("JT_TEST_CAMERA");
        return on;
    }

    // <width>x<height>@<frames per second>
    bool setMode(const QString &mode)
    {
        const auto match = QRegularExpression(QStringLiteral("^(\\d{2,4})x(\\d{2,4})@(\\d{1,3})$")).match(mode);
        const int newFps = match.captured(3).toInt();
        if (!match.hasMatch() || newFps < 1)
            return false;

        size = QSize(match.captured(1).toInt(), match.captured(2).toInt());
        fps = newFps;
        drawBars();
        timer.setInterval(qMax(1, 1000 / fps));
        return true;
    }

    void start(QAbstractVideoSurface *newSurface)
    {
        surface = newSurface;
        timer.start();
    }

    void stop() { timer.stop(); }

private:
    void drawBars()
    {
        static const QVector<QColor> colors { Qt::white, Qt::yellow, Qt::cyan, Qt::green, Qt::magenta, Qt::red, Qt::blue };
        bars = QImage(size, QImage::Format_RGB32);
        QPainter painter(&bars);
        for (int i = 0; i < colors.size(); ++i) {
            const int left = size.width() * i / colors.size();
            painter.fillRect(left, 0, size.width() - left, size.height(), colors.at(i));
        }
    }

    void shoot()
    {
        if (!surface)
            return;

        QImage image = bars.copy();
        {
            QPainter painter(&image);
            const int period = 2 * fps;
            painter.fillRect(size.width() * (number % period) / period, 0, size.width() / 20, size.height(), Qt::black);
            for (int bit = 0; bit < 16; ++bit) {
                const int left = size.width() * bit / 16;
                painter.fillRect(left, 0, size.width() * (bit + 1) / 16 - left, size.height() / 8,
                                 (number >> (15 - bit)) & 1 ? Qt::white : Qt::black);
            }
        }
        ++number;

#ifdef Q_OS_WIN
        image = image.mirrored(false, true); // cameras give it upside down there, and the grabber counts on it
#endif
        surface->present(QVideoFrame(image));
    }

    QTimer timer;
    QPointer<QAbstractVideoSurface> surface;
    QImage bars;
    QSize size { 640, 480 };
    int fps = 30;
    quint16 number = 0;
};

#endif
