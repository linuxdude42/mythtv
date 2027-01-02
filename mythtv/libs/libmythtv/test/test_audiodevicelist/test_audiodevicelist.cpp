/*
 *  Class TestAudioDeviceList
 *
 *  Copyright (C) 2026 David Hampton
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program; if not, write to the Free Software
 *   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301 USA
 */

#include "test_audiodevicelist.h"

#include <QStringList>

#include "libmythtv/audio/audiooutput.h"

static const QStringList kOld { "ALSA:default", "PulseAudio:default" };
static const QStringList kRemote { "PipeWire:raop" };

void TestAudioDeviceList::test_filter_data(void)
{
    QTest::addColumn<QStringList>("devices");
    QTest::addColumn<QString>("current");
    QTest::addColumn<bool>("hideOld");
    QTest::addColumn<bool>("showRemote");
    QTest::addColumn<QStringList>("expected");

    const QStringList pipewire { "PipeWire:default", "PipeWire:usb" };
    const QStringList other { "/dev/dsp", "JACK:", "NULL" };

    QTest::newRow("show everything")
        << kOld + pipewire + kRemote + other << "ALSA:default" << false << true
        << kOld + pipewire + kRemote + other;
    QTest::newRow("hide remote")
        << kOld + pipewire + kRemote + other << "ALSA:default" << false << false
        << kOld + pipewire + other;
    QTest::newRow("hide remote, keep the current device")
        << pipewire + kRemote + other << kRemote[0] << false << false
        << pipewire + kRemote + other;
    QTest::newRow("show remote, hide old")
        << kOld + pipewire + kRemote + other << "NULL" << true << true
        << pipewire + kRemote + other;
    QTest::newRow("hide old")
        << kOld + pipewire + other << "PipeWire:default" << true << false
        << pipewire + other;
    QTest::newRow("keep the current device")
        << kOld + pipewire + other << "ALSA:default" << true << false
        << QStringList("ALSA:default") + pipewire + other;
    QTest::newRow("pipewire isn't running")
        << kOld + other << "ALSA:default" << true << false
        << kOld + other;
    QTest::newRow("pipewire has no outputs")
        << kOld + QStringList("PipeWire:default") + other << "NULL" << true << false
        << kOld + QStringList("PipeWire:default") + other;
    QTest::newRow("only hidden remote pipewire outputs")
        << kOld + QStringList("PipeWire:default") + kRemote + other << "NULL" << true << false
        << kOld + QStringList("PipeWire:default") + other;
    QTest::newRow("only remote pipewire outputs, show remote")
        << kOld + QStringList("PipeWire:default") + kRemote + other << "NULL" << true << true
        << QStringList("PipeWire:default") + kRemote + other;
    QTest::newRow("only remote pipewire outputs, keep the current device")
        << kOld + QStringList("PipeWire:default") + kRemote + other << kRemote[0] << true << false
        << QStringList("PipeWire:default") + kRemote + other;
}

void TestAudioDeviceList::test_filter(void)
{
    QFETCH(QStringList, devices);
    QFETCH(QString, current);
    QFETCH(bool, hideOld);
    QFETCH(bool, showRemote);
    QFETCH(QStringList, expected);

    AudioOutput::ADCVect list;
    list.reserve(devices.size());
    for (const auto & name : std::as_const(devices))
    {
        AudioOutput::AudioDeviceConfig device(name, name);
        device.m_remote = kRemote.contains(name);
        list.append(device);
    }

    QStringList actual;
    const AudioOutput::ADCVect result =
        AudioOutput::FilterOutputList(list, current, hideOld, showRemote);
    actual.reserve(result.size());
    for (const auto & device : result)
        actual.append(device.m_name);
    QCOMPARE(actual, expected);
}

QTEST_APPLESS_MAIN(TestAudioDeviceList)

#include "moc_test_audiodevicelist.cpp"
