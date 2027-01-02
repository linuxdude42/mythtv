/*
 * Copyright (C) 2026 David Hampton
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301, USA.
 */

#ifndef AUDIOOUTPUTPIPEWIRE
#define AUDIOOUTPUTPIPEWIRE

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <map>
#include <set>
#include <vector>

#include <pipewire/pipewire.h>

#include <QString>

#include "audiooutputbase.h"

/**
 * \brief Audio output using the native PipeWire API.
 *
 * The device name selects where the audio goes:
 *
 *  - "PipeWire:default" leaves the choice to the session manager (normally
 *    WirePlumber).  Audio goes to the default output, follows it when it
 *    changes, and can be moved with the desktop's volume control.
 *
 *  - "PipeWire:<node.name>" always uses the named output.  If the output
 *    isn't there, or goes away, the stream waits for it to come back
 *    instead of being moved to a different output.  This needs WirePlumber
 *    0.5.  Older versions use the default output if this one is missing.
 *
 * MythTV pushes audio but PipeWire pulls it, from a real time thread.  They
 * are connected by a lock free ring buffer with one writer and one reader.
 * The reader must never block, so it doesn't lock, allocate or log.
 */
class AudioOutputPipeWire : public AudioOutputBase
{
  public:
    static constexpr const char *kPrefix { "PipeWire:" };

    explicit AudioOutputPipeWire(const AudioSettings &settings);
    ~AudioOutputPipeWire() override;

    struct DeviceInfo
    {
        QString m_name; ///< Includes the prefix
        QString m_desc;
        bool    m_remote {false}; ///< Sends the audio to another system
        AudioOutputSettings m_settings; ///< Capabilities from the same snapshot
    };
    using DeviceList = std::vector<DeviceInfo>;
    /// Get all of the outputs, starting with the default.
    static DeviceList GetDevices(void);

    AudioOutputSettings* GetOutputSettingsCleaned(bool digital = true) override; // AudioOutputBase
    AudioOutputSettings* GetOutputSettingsUsers(bool digital = false) override; // AudioOutputBase
    bool CanPassthrough(int samplerate, int channels,
                        AVCodecID codec, int profile) const override; // AudioOutputBase
    void Drain(void) override; // AudioOutputBase
    bool RefreshCapabilities(void) override; // AudioOutput
    void Reconfigure(const AudioSettings &settings) override; // AudioOutputBase

  protected:
    int GetVolumeChannel(int channel) const override; // VolumeBase
    void SetVolumeChannel(int channel, int volume) override; // VolumeBase

    AudioOutputSettings* GetOutputSettings(bool digital) override; // AudioOutputBase
    bool OpenDevice(void) override; // AudioOutputBase
    void CloseDevice(void) override; // AudioOutputBase
    void WriteAudio(unsigned char *aubuf, int size) override; // AudioOutputBase
    void DiscardDeviceAudio(void) override; // AudioOutputBase
    bool SupportsPartialWrites(void) const override { return true; } // AudioOutputBase
    int GetBufferedOnSoundcard(void) const override; // AudioOutputBase

  private:
    using clock = std::chrono::steady_clock;

    static constexpr int kMaxChannels { 8 };

    struct Capabilities
    {
        bool m_valid {false}; // the server answered
        bool m_available {false};
        QString m_name;
        QString m_target; // an explicit desktop routing override
        int m_channels {2};
        unsigned int m_features {FEATURE_NONE};
        std::map<unsigned int,std::set<int>> m_rates;
        bool operator==(const Capabilities&) const = default;
    };
    using CapabilityList = std::array<Capabilities,2>;
    static CapabilityList ScanCapabilities(const QString &main, const QString &digital,
                                           uint32_t streamNode, bool streamDigital,
                                           const std::array<QString,2> &routes);
    static AudioOutputSettings MakeSettings(const Capabilities &caps);
    static void CleanSettings(AudioOutputSettings &settings, const Capabilities &caps);
    bool ApplyCapabilities(const CapabilityList &caps);

    static QString TargetName(const QString &device);
    bool IsDigital(void) const { return m_passthru || m_enc; }
    QString Target(void) const;
    std::chrono::nanoseconds BytesToTime(uint64_t bytes) const;
    uint64_t TimeToBytes(std::chrono::nanoseconds time) const;

    // The thread loop's lock must be held when calling these functions.
    bool ConnectStream(void);
    void DestroyStream(void);
    void ApplyVolume(void);
    bool ControlsStreamVolume(void) const { return m_internalVol && !SWVolume(); }

    // Used by the output thread
    size_t FillLimit(void) const;
    void CopyToRing(const unsigned char *data, size_t size);
    void WriteStalled(int size);

    // Called by PipeWire
    static void StateChangedCallback(void *arg, enum pw_stream_state old,
                                     enum pw_stream_state state, const char *error);
    static void ProcessCallback(void *arg);
    void StateChanged(enum pw_stream_state state, const char *error);
    void Process(void);
    static const pw_stream_events kStreamEvents;

    pw_thread_loop             *m_loop            {nullptr};
    pw_stream                  *m_stream          {nullptr};
    std::atomic<pw_stream_state> m_state          {PW_STREAM_STATE_UNCONNECTED};

    // Only the producer updates capabilities. The snapshot is obtained
    // independently of the playback stream and never on its realtime thread.
    CapabilityList              m_capabilities {};
    std::future<CapabilityList> m_capabilityQuery;
    clock::time_point           m_nextCapabilityQuery {};
    uint32_t                    m_queryStreamNode {PW_ID_ANY};
    bool                        m_customSettings {false};
    bool                        m_refreshPending {false};
    std::atomic<uint32_t>       m_streamNode {PW_ID_ANY};
    // Protected by the PipeWire thread-loop lock while a stream exists.
    std::array<QString,2>       m_routingOverride {};

    /// Mute here, because the session manager saves a stream's mute control
    /// and would mute the next stream too.
    std::atomic<bool>           m_silent          {false};
    // Percent.  Protected by the thread loop's lock while a stream exists.
    std::array<int,kMaxChannels> m_volumes        {};

    // The ring buffer.  Positions are the total number of bytes, and only
    // ever increase.  The fill level is the difference between them.
    std::vector<unsigned char>  m_ring;
    std::atomic<uint64_t>       m_writePos        {0}; // set by the writer
    std::atomic<uint64_t>       m_discardPos      {0}; // set by the writer
    std::atomic<uint64_t>       m_readPos         {0}; // set by the reader
    /// Time (steady_clock, in ns) that the last sample taken from the ring
    /// buffer will be heard.
    std::atomic<int64_t>        m_heardTime       {0};
    // Discard invalidates a presentation timestamp from before the flush,
    // without letting the writer update the reader's timing snapshot.
    std::atomic<uint32_t>       m_flushGeneration {0};
    std::atomic<uint32_t>       m_heardGeneration {0};
    /// Odd while the reader is changing m_readPos and m_heardTime.
    std::atomic<uint32_t>       m_sequence        {0};
    std::atomic<uint32_t>       m_requestSize     {0}; // bytes
    std::atomic<uint32_t>       m_cycles          {0};
    std::atomic<uint32_t>       m_underruns       {0};

    // Only used by the output thread
    bool                        m_stalled         {false};
    uint32_t                    m_stalledCycle    {0};
    uint32_t                    m_lastUnderruns   {0};
    clock::time_point           m_lastConnect;
};

#endif // AUDIOOUTPUTPIPEWIRE

/* vim: set expandtab tabstop=4 shiftwidth=4: */
