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

#include "audiooutputpipewire.h"

// C++ headers
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>

// PipeWire headers
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/utils/result.h>

// Qt headers
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>

// MythTV headers
#include "libmythbase/mythcorecontext.h"
#include "libmythbase/mythlogging.h"

#define LOC QString("PipeWire: ")

static constexpr std::chrono::milliseconds kFragmentTime  {  25ms };
static constexpr std::chrono::milliseconds kBufferTime    { 100ms };
/// Longest time to wait for an answer from the PipeWire server
static constexpr std::chrono::nanoseconds  kServerTimeout {    2s };
/// Playback has stopped if nothing is taken from the ring buffer for this long
static constexpr std::chrono::milliseconds kStallTime     { 500ms };
static constexpr std::chrono::seconds      kReconnectTime {    5s };
static constexpr std::chrono::seconds      kCapabilityInterval { 2s };

static constexpr unsigned int kCodecFeatures
    { FEATURE_AC3 | FEATURE_DTS | FEATURE_EAC3 | FEATURE_TRUEHD | FEATURE_DTSHD };

static void InitPipeWire(void)
{
    // This is never undone because another library in this process, like the
    // PipeWire plugin for ALSA, may also be using it.
    static std::once_flag s_once;
    std::call_once(s_once, [](){ pw_init(nullptr, nullptr); });
}

//////////////////////////////////////////////////////////////////////////////
// Finding outputs
//////////////////////////////////////////////////////////////////////////////

namespace {

struct Sink
{
    uint32_t     m_id {PW_ID_ANY};
    QString      m_serial;
    QString      m_name;
    QString      m_desc;
    bool         m_remote   {false};
    int          m_channels {0};
    unsigned int m_features {FEATURE_NONE}; // compressed formats
    std::map<unsigned int,std::set<int>> m_rates; // IEC958 carrier rates by feature
    pw_proxy    *m_proxy    {nullptr};
    spa_hook     m_listener {};
};

/**
 * Get a list of the outputs known to the PipeWire server.
 *
 * This is a snapshot.  It uses its own connection to the server, and is
 * finished with it by the time that the constructor returns.
 */
class SinkList
{
  public:
    explicit SinkList(uint32_t streamNode = PW_ID_ANY);
    ~SinkList();
    SinkList(const SinkList &) = delete;
    SinkList &operator=(const SinkList &) = delete;

    bool IsValid(void) const { return m_valid; }
    const std::vector<std::unique_ptr<Sink>>& Sinks(void) const { return m_sinks; }
    const Sink *Find(const QString &name) const;
    const Sink *Default(void) const { return Find(m_default); }
    const Sink *StreamTarget(void) const;
    bool HasStreamTarget(void) const
        { return !m_targetObject.isEmpty() || !m_targetNode.isEmpty(); }

  private:
    void Query(void);

    static void CoreDone(void *arg, uint32_t id, int seq);
    static void CoreError(void *arg, uint32_t id, int seq, int res, const char *message);
    static void RegistryGlobal(void *arg, uint32_t id, uint32_t permissions,
                               const char *type, uint32_t version,
                               const spa_dict *props);
    static void NodeInfo(void *arg, const pw_node_info *info);
    static void NodeParam(void *arg, int seq, uint32_t id, uint32_t index,
                          uint32_t next, const spa_pod *param);
    static int MetadataProperty(void *arg, uint32_t subject, const char *key,
                                const char *type, const char *value);
    static void Timeout(void *arg, uint64_t expirations);

    pw_main_loop *m_loop             {nullptr};
    pw_context   *m_context          {nullptr};
    pw_core      *m_core             {nullptr};
    pw_registry  *m_registry         {nullptr};
    pw_proxy     *m_metadata         {nullptr};
    spa_source   *m_timer            {nullptr};
    spa_hook      m_coreListener     {};
    spa_hook      m_registryListener {};
    spa_hook      m_metadataListener {};
    int           m_pending          {0};
    int           m_syncsNeeded      {2};
    bool          m_valid            {false};
    QString       m_default;
    uint32_t      m_streamNode {PW_ID_ANY};
    QString       m_targetObject;
    QString       m_targetNode;
    std::vector<std::unique_ptr<Sink>> m_sinks;
};

SinkList::SinkList(uint32_t streamNode) : m_streamNode(streamNode)
{
    InitPipeWire();
    Query();
}

void SinkList::Query()
{
    static const pw_core_events s_coreEvents = [](){
        pw_core_events events {};
        events.version = PW_VERSION_CORE_EVENTS;
        events.done    = CoreDone;
        events.error   = CoreError;
        return events;
    }();
    static const pw_registry_events s_registryEvents = [](){
        pw_registry_events events {};
        events.version = PW_VERSION_REGISTRY_EVENTS;
        events.global  = RegistryGlobal;
        return events;
    }();

    m_loop = pw_main_loop_new(nullptr);
    if (!m_loop)
        return;
    pw_loop *loop = pw_main_loop_get_loop(m_loop);
    m_context = pw_context_new(loop, nullptr, 0);
    if (!m_context)
        return;
    m_core = pw_context_connect(m_context, nullptr, 0);
    if (!m_core)
    {
        LOG(VB_AUDIO, LOG_INFO, LOC + QString("Can't connect to the server: %1")
            .arg(spa_strerror(-errno)));
        return;
    }
    pw_core_add_listener(m_core, &m_coreListener, &s_coreEvents, this);
    m_registry = pw_core_get_registry(m_core, PW_VERSION_REGISTRY, 0);
    if (!m_registry)
        return;
    pw_registry_add_listener(m_registry, &m_registryListener, &s_registryEvents, this);

    m_timer = pw_loop_add_timer(loop, Timeout, this);
    if (!m_timer)
        return;
    timespec timeout {};
    timeout.tv_sec = std::chrono::duration_cast<std::chrono::seconds>(kServerTimeout).count();
    if (pw_loop_update_timer(loop, m_timer, &timeout, nullptr, false) < 0)
        return;

    // The server answers requests in order.  The first sync is finished when
    // all of the objects are known, and the second when all of the questions
    // asked about those objects have been answered.
    m_pending = pw_core_sync(m_core, PW_ID_CORE, 0);
    if (m_pending >= 0)
        pw_main_loop_run(m_loop);
}

SinkList::~SinkList()
{
    for (const auto & sink : m_sinks)
    {
        if (sink->m_proxy)
        {
            spa_hook_remove(&sink->m_listener);
            pw_proxy_destroy(sink->m_proxy);
        }
    }
    if (m_metadata)
    {
        spa_hook_remove(&m_metadataListener);
        pw_proxy_destroy(m_metadata);
    }
    if (m_registry)
    {
        spa_hook_remove(&m_registryListener);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        pw_proxy_destroy(reinterpret_cast<pw_proxy*>(m_registry));
    }
    if (m_core)
    {
        spa_hook_remove(&m_coreListener);
        pw_core_disconnect(m_core);
    }
    if (m_timer)
        pw_loop_destroy_source(pw_main_loop_get_loop(m_loop), m_timer);
    if (m_context)
        pw_context_destroy(m_context);
    if (m_loop)
        pw_main_loop_destroy(m_loop);
}

const Sink *SinkList::Find(const QString &name) const
{
    auto it = std::ranges::find_if(m_sinks,
        [&name](const auto & sink){ return sink->m_name == name; });
    return (it != m_sinks.end()) ? it->get() : nullptr;
}

void SinkList::CoreDone(void *arg, uint32_t id, int seq)
{
    auto *list = static_cast<SinkList*>(arg);
    if (id != PW_ID_CORE || seq != list->m_pending)
        return;
    if (--list->m_syncsNeeded > 0)
    {
        list->m_pending = pw_core_sync(list->m_core, PW_ID_CORE, 0);
        return;
    }
    list->m_valid = true;
    pw_main_loop_quit(list->m_loop);
}

void SinkList::CoreError(void *arg, uint32_t id, int /*seq*/, int res, const char *message)
{
    auto *list = static_cast<SinkList*>(arg);
    LOG(VB_AUDIO, LOG_WARNING, LOC + QString("Error getting outputs: %1 (%2)")
        .arg(message, spa_strerror(res)));
    // An object may disappear while it is being queried.  Only losing the
    // connection to the server is fatal.
    if (id == PW_ID_CORE && res == -EPIPE)
        pw_main_loop_quit(list->m_loop);
}

void SinkList::Timeout(void *arg, uint64_t /*expirations*/)
{
    LOG(VB_GENERAL, LOG_ERR, LOC + "No answer from the server");
    pw_main_loop_quit(static_cast<SinkList*>(arg)->m_loop);
}

/// Handle all of an output's properties.  The registry only has some of them.
void SinkList::NodeInfo(void *arg, const pw_node_info *info)
{
    auto *sink = static_cast<Sink*>(arg);
    if (!info->props)
        return;
    // Outputs that use RTP directly don't say that they use the network.
    sink->m_remote =
        spa_atob(spa_dict_lookup(info->props, PW_KEY_NODE_NETWORK)) ||
        spa_dict_lookup(info->props, "rtp.media") != nullptr;
}

void SinkList::RegistryGlobal(void *arg, uint32_t id, uint32_t /*permissions*/,
                              const char *type, uint32_t /*version*/,
                              const spa_dict *props)
{
    static const pw_node_events s_nodeEvents = [](){
        pw_node_events events {};
        events.version = PW_VERSION_NODE_EVENTS;
        events.info    = NodeInfo;
        events.param   = NodeParam;
        return events;
    }();
    static const pw_metadata_events s_metadataEvents = [](){
        pw_metadata_events events {};
        events.version  = PW_VERSION_METADATA_EVENTS;
        events.property = MetadataProperty;
        return events;
    }();

    auto *list = static_cast<SinkList*>(arg);
    if (!props)
        return;

    if (spa_streq(type, PW_TYPE_INTERFACE_Metadata))
    {
        if (list->m_metadata ||
            !spa_streq(spa_dict_lookup(props, PW_KEY_METADATA_NAME), "default"))
            return;
        list->m_metadata = static_cast<pw_proxy*>(
            pw_registry_bind(list->m_registry, id, type, PW_VERSION_METADATA, 0));
        if (list->m_metadata)
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            pw_metadata_add_listener(reinterpret_cast<pw_metadata*>(list->m_metadata),
                                     &list->m_metadataListener, &s_metadataEvents, list);
        }
        return;
    }

    if (!spa_streq(type, PW_TYPE_INTERFACE_Node))
        return;
    const char *mclass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    if (!spa_streq(mclass, "Audio/Sink") && !spa_streq(mclass, "Audio/Duplex"))
        return;
    const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    if (!name)
        return;
    const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);

    auto sink = std::make_unique<Sink>();
    sink->m_id = id;
    sink->m_serial = QString::fromUtf8(spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL));
    sink->m_name = QString::fromUtf8(name);
    sink->m_desc = QString::fromUtf8(desc ? desc : name);
    sink->m_proxy = static_cast<pw_proxy*>(
        pw_registry_bind(list->m_registry, id, type, PW_VERSION_NODE, 0));
    if (sink->m_proxy)
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        auto *node = reinterpret_cast<pw_node*>(sink->m_proxy);
        pw_node_add_listener(node, &sink->m_listener, &s_nodeEvents, sink.get());
        pw_node_enum_params(node, 0, SPA_PARAM_EnumFormat, 0, UINT32_MAX, nullptr);
    }
    list->m_sinks.push_back(std::move(sink));
}

unsigned int CodecToFeature(uint32_t codec)
{
    switch (codec)
    {
        case SPA_AUDIO_IEC958_CODEC_AC3:    return FEATURE_AC3;
        case SPA_AUDIO_IEC958_CODEC_DTS:    return FEATURE_DTS;
        case SPA_AUDIO_IEC958_CODEC_EAC3:   return FEATURE_EAC3;
        case SPA_AUDIO_IEC958_CODEC_TRUEHD: return FEATURE_TRUEHD;
        case SPA_AUDIO_IEC958_CODEC_DTSHD:  return FEATURE_DTSHD;
        default:                            return FEATURE_NONE;
    }
}

/// Whether an integer SPA rate property includes the specified carrier rate.
/// An omitted property leaves the rate unconstrained.
static bool AllowsRate(const spa_pod_prop *prop, int rate)
{
    if (!prop)
        return true;

    uint32_t count = 0;
    uint32_t choice = 0;
    const spa_pod *values = spa_pod_get_values(&prop->value, &count, &choice);
    if (values->type != SPA_TYPE_Int || values->size != sizeof(int32_t) || !count)
        return false;
    const auto *v = static_cast<const int32_t*>(SPA_POD_BODY_CONST(values));

    switch (choice)
    {
        case SPA_CHOICE_None:
            return rate == v[0];
        case SPA_CHOICE_Enum:
            return std::find(v, v + count, rate) != v + count;
        case SPA_CHOICE_Range:
            return count >= 3 && rate >= v[1] && rate <= v[2];
        case SPA_CHOICE_Step:
            return count >= 4 && v[3] > 0 && rate >= v[1] && rate <= v[2] &&
                (static_cast<int64_t>(rate) - v[1]) % v[3] == 0;
        default:
            return false;
    }
}

/// Handle one of the formats supported by an output.
void SinkList::NodeParam(void *arg, int /*seq*/, uint32_t id, uint32_t /*index*/,
                         uint32_t /*next*/, const spa_pod *param)
{
    auto *sink = static_cast<Sink*>(arg);
    uint32_t type = 0;
    uint32_t subtype = 0;
    if (id != SPA_PARAM_EnumFormat || !param ||
        spa_format_parse(param, &type, &subtype) < 0 ||
        type != SPA_MEDIA_TYPE_audio)
        return;

    uint32_t key = 0;
    if (subtype == SPA_MEDIA_SUBTYPE_raw)
        key = SPA_FORMAT_AUDIO_channels;
    else if (subtype == SPA_MEDIA_SUBTYPE_iec958)
        key = SPA_FORMAT_AUDIO_iec958Codec;
    else
        return;
    const spa_pod_prop *prop = spa_pod_find_prop(param, nullptr, key);
    if (!prop)
        return;

    // The property is either one value, or a set of alternatives.
    uint32_t count = 0;
    uint32_t choice = 0;
    const spa_pod *values = spa_pod_get_values(&prop->value, &count, &choice);
    if (values->size != sizeof(uint32_t))
        return;
    const auto *value = static_cast<const uint32_t*>(SPA_POD_BODY_CONST(values));
    const spa_pod_prop *rateProp = spa_pod_find_prop(param, nullptr, SPA_FORMAT_AUDIO_rate);
    // Only carrier rates that MythTV can actually produce.
    static constexpr std::array<int,7> kCarrierRates
        { 32000, 44100, 48000, 88200, 96000, 176400, 192000 };

    for (uint32_t i = 0; i < count; i++)
    {
        if (subtype == SPA_MEDIA_SUBTYPE_iec958)
        {
            unsigned int feature = CodecToFeature(value[i]);
            if (feature == FEATURE_NONE)
                continue;
            auto &rates = sink->m_rates[feature];
            for (int rate : kCarrierRates)
            {
                if (AllowsRate(rateProp, rate))
                    rates.insert(rate);
            }
            if (!rates.empty())
                sink->m_features |= feature;
        }
        else
            sink->m_channels = std::max(sink->m_channels, static_cast<int>(std::min(value[i], 64U)));
    }
}

int SinkList::MetadataProperty(void *arg, uint32_t subject, const char *key,
                               const char */*type*/, const char *value)
{
    auto *list = static_cast<SinkList*>(arg);
    if (subject == PW_ID_CORE && spa_streq(key, "default.audio.sink"))
    {
        list->m_default = QJsonDocument::fromJson(QByteArray(value)).object()
            .value("name").toString();
    }
    else if (subject == list->m_streamNode)
    {
        if (spa_streq(key, "target.object"))
            list->m_targetObject = QString::fromUtf8(value);
        else if (spa_streq(key, "target.node"))
            list->m_targetNode = QString::fromUtf8(value);
    }
    return 0;
}

const Sink *SinkList::StreamTarget() const
{
    // WirePlumber uses an object serial for target.object and a global ID
    // for the older target.node key. Both can also specify a node name.
    const bool serial = !m_targetObject.isEmpty();
    const QString target = serial ? m_targetObject : m_targetNode;
    if (target.isEmpty() || target == "-1")
        return nullptr;
    auto it = std::ranges::find_if(m_sinks, [&](const auto &sink)
        { return sink->m_name == target ||
                 (serial ? sink->m_serial : QString::number(sink->m_id)) == target; });
    return it == m_sinks.end() ? nullptr : it->get();
}

} // namespace

AudioOutputPipeWire::DeviceList AudioOutputPipeWire::GetDevices(void)
{
    DeviceList devices;
    SinkList list;
    if (!list.IsValid())
        return devices;
    auto settingsFor = [](const Sink *sink)
    {
        Capabilities caps;
        if (sink)
        {
            caps.m_channels = std::clamp(sink->m_channels, 2, kMaxChannels);
            caps.m_features = sink->m_features;
        }
        auto settings = MakeSettings(caps);
        settings.GetCleaned();
        CleanSettings(settings, caps);
        return settings;
    };

    devices.reserve(list.Sinks().size() + 1);
    devices.push_back({ QString(kPrefix) + "default", tr("PipeWire default output."),
                        false, settingsFor(list.Default()) });
    for (const auto & sink : list.Sinks())
        devices.push_back({ kPrefix + sink->m_name, sink->m_desc, sink->m_remote,
                            settingsFor(sink.get()) });
    return devices;
}

//////////////////////////////////////////////////////////////////////////////
// Capabilities
//////////////////////////////////////////////////////////////////////////////

AudioOutputPipeWire::AudioOutputPipeWire(const AudioSettings &settings) :
    AudioOutputBase(settings)
{
    InitPipeWire();
    m_customSettings = settings.m_custom != nullptr;
    m_volumes.fill(100);

    if (m_passthruDevice.startsWith(kPrefix) && m_passthruDevice != m_mainDevice)
    {
        m_discreteDigital = true;
    }
    else
    {
        if (m_passthruDevice != "auto" && m_passthruDevice.toLower() != "default" &&
            m_passthruDevice != m_mainDevice)
        {
            LOG(VB_GENERAL, LOG_WARNING, LOC +
                QString("Digital output device '%1' isn't a PipeWire device, using '%2'")
                .arg(m_passthruDevice, m_mainDevice));
        }
        m_passthruDevice = m_mainDevice;
    }

    InitSettings(settings);
    if (settings.m_init)
        Reconfigure(settings);
}

AudioOutputPipeWire::~AudioOutputPipeWire()
{
    KillAudio();
}

/// Get the node name for a device, or an empty string for the default output.
QString AudioOutputPipeWire::TargetName(const QString &device)
{
    QString name = device;
    if (name.startsWith(kPrefix))
        name.remove(0, static_cast<int>(strlen(kPrefix)));
    return (name == "default") ? QString() : name;
}

QString AudioOutputPipeWire::Target(void) const
{
    return TargetName(IsDigital() ? m_passthruDevice : m_mainDevice);
}

AudioOutputPipeWire::CapabilityList AudioOutputPipeWire::ScanCapabilities(
    const QString &main, const QString &digital, uint32_t streamNode, bool streamDigital,
    const std::array<QString,2> &routes)
{
    SinkList list(streamNode);
    CapabilityList result;
    if (!list.IsValid())
        return result;

    for (size_t i = 0; i < result.size(); ++i)
    {
        const QString &name = i == 0 ? main : digital;
        auto &caps = result[i];
        const Sink *sink = name.isEmpty() ? list.Default() : list.Find(name);
        if (name.isEmpty())
        {
            // A move requested by the desktop overrides the default target.
            // A re-created stream has no target metadata initially, so carry
            // forward the explicit route as long as that device still exists.
            const Sink *target = i == static_cast<size_t>(streamDigital) &&
                list.HasStreamTarget() ? list.StreamTarget() : list.Find(routes[i]);
            if (target)
            {
                caps.m_target = target->m_name;
                sink = target;
            }
        }
        caps.m_valid = true;
        caps.m_available = sink != nullptr;
        caps.m_name = sink ? sink->m_name : name;
        if (sink)
        {
            caps.m_channels = std::clamp(sink->m_channels, 2, kMaxChannels);
            caps.m_features = sink->m_features;
            caps.m_rates = sink->m_rates;
        }
    }
    return result;
}

AudioOutputSettings AudioOutputPipeWire::MakeSettings(const Capabilities &caps)
{
    AudioOutputSettings settings;

    // PipeWire converts PCM to the rate and format used by the device.
    for (int rate = settings.GetNextRate(); rate != 0; rate = settings.GetNextRate())
        settings.AddSupportedRate(rate);
    for (AudioFormat fmt = settings.GetNextFormat(); fmt != FORMAT_NONE;
         fmt = settings.GetNextFormat())
    {
        if (fmt != FORMAT_S24)
            settings.AddSupportedFormat(fmt);
    }
    for (int i = 2; i <= caps.m_channels; i++)
        settings.AddSupportedChannels(i);
    if (caps.m_features != 0)
        settings.setPassthrough(1);
    return settings;
}

void AudioOutputPipeWire::CleanSettings(AudioOutputSettings &settings,
                                       const Capabilities &caps)
{
    if (!settings.IsInvalid())
    {
        settings.setFeature(false, static_cast<int>(kCodecFeatures));
        settings.setFeature(caps.m_features);
    }
}

AudioOutputSettings* AudioOutputPipeWire::GetOutputSettings(bool digital)
{
    size_t index = digital ? 1 : 0;
    QString main = TargetName(m_mainDevice);
    QString passthru = TargetName(m_passthruDevice);
    auto caps = ScanCapabilities(main, passthru, PW_ID_ANY, false, {});
    m_capabilities[index] = caps[index];
    if (!m_discreteDigital)
        m_capabilities[1] = m_capabilities[0];
    if (!caps[index].m_valid)
        return nullptr;
    // Keep reporting absent devices as unavailable in the setup screens,
    // but allow playback to wait for a device that has not appeared yet.
    if (!(digital ? passthru : main).isEmpty() && !caps[index].m_available &&
        m_source == AUDIOOUTPUT_UNKNOWN)
        return nullptr;
    return new AudioOutputSettings(MakeSettings(caps[index]));
}

bool AudioOutputPipeWire::ApplyCapabilities(const CapabilityList &caps)
{
    if (!caps[0].m_valid)
        return false; // leave the last known settings intact on server failure
    CapabilityList next = caps;
    if (!m_discreteDigital)
        next[1] = next[0];

    if (next == m_capabilities)
        return false;

    bool changed = false;
    for (size_t i = 0; i < next.size(); ++i)
    {
        changed |= next[i].m_valid != m_capabilities[i].m_valid ||
            next[i].m_channels != m_capabilities[i].m_channels ||
            next[i].m_features != m_capabilities[i].m_features ||
            next[i].m_rates != m_capabilities[i].m_rates;
    }

    if (m_loop)
        pw_thread_loop_lock(m_loop);
    for (size_t i = 0; i < next.size(); ++i)
        m_routingOverride[i] = next[i].m_target;
    if (m_loop)
        pw_thread_loop_unlock(m_loop);

    m_capabilities = std::move(next);
    if (changed)
    {
        auto main = MakeSettings(m_capabilities[0]);
        auto digital = MakeSettings(m_capabilities[1]);
        main.GetCleaned();
        digital.GetCleaned();
        CleanSettings(main, m_capabilities[0]);
        CleanSettings(digital, m_capabilities[1]);
        UpdateOutputSettings(main, digital);
        m_refreshPending = true;
    }
    return changed;
}

bool AudioOutputPipeWire::RefreshCapabilities()
{
    if (m_customSettings)
        return false;

    if (m_capabilityQuery.valid())
    {
        if (m_capabilityQuery.wait_for(0ms) != std::future_status::ready)
            return false;
        auto caps = m_capabilityQuery.get();
        // A normal format change or a server reconnect may have replaced
        // the stream while the query was in progress.
        if (m_queryStreamNode == m_streamNode && ApplyCapabilities(caps))
            return true;
    }
    if (clock::now() >= m_nextCapabilityQuery)
    {
        m_nextCapabilityQuery = clock::now() + kCapabilityInterval;
        m_queryStreamNode = m_streamNode;
        std::array<QString,2> routes
            { m_capabilities[0].m_target, m_capabilities[1].m_target };
        m_capabilityQuery = std::async(std::launch::async, ScanCapabilities,
                                        TargetName(m_mainDevice),
                                        TargetName(m_passthruDevice),
                                        m_queryStreamNode,
                                        IsDigital() && m_discreteDigital, routes);
    }
    return false;
}

void AudioOutputPipeWire::Reconfigure(const AudioSettings &settings)
{
    // Music outputs can be reused across tracks. Refresh the settings at that
    // boundary as well if the producer has not already done so.
    if (!m_customSettings && !m_refreshPending && m_source == AUDIOOUTPUT_MUSIC && m_loop)
    {
        std::array<QString,2> routes
            { m_capabilities[0].m_target, m_capabilities[1].m_target };
        auto caps = ScanCapabilities(TargetName(m_mainDevice),
                                     TargetName(m_passthruDevice),
                                     m_streamNode.load(),
                                     IsDigital() && m_discreteDigital, routes);
        ApplyCapabilities(caps);
    }
    m_refreshPending = false;
    AudioOutputBase::Reconfigure(settings);
}

/**
 * The base class guesses which formats can be passed through from the number
 * of channels and the sample rate.  PipeWire has a list for each output, and
 * won't connect a stream with any other format, so don't guess.
 */
AudioOutputSettings* AudioOutputPipeWire::GetOutputSettingsCleaned(bool digital)
{
    AudioOutputSettings *settings = AudioOutputBase::GetOutputSettingsCleaned(digital);
    if (!settings->IsInvalid())
    {
        CleanSettings(*settings, m_capabilities[digital && m_discreteDigital ? 1 : 0]);
    }
    return settings;
}

AudioOutputSettings* AudioOutputPipeWire::GetOutputSettingsUsers(bool digital)
{
    AudioOutputSettings *settings = AudioOutputBase::GetOutputSettingsUsers(digital);
    // PipeWire always sends DTS-HD as eight channels.
    if (settings->canFeature(FEATURE_DTSHD) && settings->GetMaxHDRate() != 768000)
        settings->setFeature(false, FEATURE_DTSHD);
    return settings;
}

bool AudioOutputPipeWire::CanPassthrough(int samplerate, int channels,
                                         AVCodecID codec, int profile) const
{
    // MythTV sends this as two channels, but PipeWire only supports eight.
    if (codec == AV_CODEC_ID_DTS && profile == AV_PROFILE_DTS_HD_HRA)
        return false;
    if (!AudioOutputBase::CanPassthrough(samplerate, channels, codec, profile))
        return false;

    unsigned int feature = FEATURE_NONE;
    switch (codec)
    {
        case AV_CODEC_ID_AC3:    feature = FEATURE_AC3; break;
        case AV_CODEC_ID_EAC3:   feature = FEATURE_EAC3; break;
        case AV_CODEC_ID_TRUEHD: feature = FEATURE_TRUEHD; break;
        case AV_CODEC_ID_DTS:
            feature = profile == AV_PROFILE_DTS_HD_MA ? FEATURE_DTSHD : FEATURE_DTS;
            break;
        default:
            return false;
    }

    // Check the rate that will actually be sent, not the decoded sample rate.
    AudioOutputSettings::GetPassthroughParams(codec, profile, samplerate, channels, true);
    const auto &rates = m_capabilities[m_discreteDigital ? 1 : 0].m_rates;
    auto it = rates.find(feature);
    return it != rates.end() && it->second.contains(samplerate);
}

//////////////////////////////////////////////////////////////////////////////
// Opening and closing the stream
//////////////////////////////////////////////////////////////////////////////

static spa_audio_format ToSpaFormat(AudioFormat format)
{
    switch (format)
    {
        case FORMAT_U8:     return SPA_AUDIO_FORMAT_U8;
        case FORMAT_S16:    return SPA_AUDIO_FORMAT_S16;
        case FORMAT_S24LSB: return SPA_AUDIO_FORMAT_S24_32;
        case FORMAT_S32:    return SPA_AUDIO_FORMAT_S32;
        case FORMAT_FLT:    return SPA_AUDIO_FORMAT_F32;
        default:            return SPA_AUDIO_FORMAT_UNKNOWN;
    }
}

/// Set the channel positions.  See the SMPTE table in audiooutputbase.cpp.
static void SetPositions(spa_audio_info_raw &info)
{
    using layout = std::array<uint32_t,8>;
    static constexpr std::array<layout,8> kLayouts {{
        { SPA_AUDIO_CHANNEL_MONO },
        { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR },
        { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC },
        { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC,
          SPA_AUDIO_CHANNEL_RC },
        { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC,
          SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR },
        { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC,
          SPA_AUDIO_CHANNEL_LFE, SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR },
        { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC,
          SPA_AUDIO_CHANNEL_LFE, SPA_AUDIO_CHANNEL_RC, SPA_AUDIO_CHANNEL_SL,
          SPA_AUDIO_CHANNEL_SR },
        { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC,
          SPA_AUDIO_CHANNEL_LFE, SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR,
          SPA_AUDIO_CHANNEL_SL, SPA_AUDIO_CHANNEL_SR },
    }};
    const layout &positions = kLayouts.at(info.channels - 1);
    std::ranges::copy(positions, std::begin(info.position));
}

const pw_stream_events AudioOutputPipeWire::kStreamEvents = [](){
    pw_stream_events events {};
    events.version       = PW_VERSION_STREAM_EVENTS;
    events.state_changed = StateChangedCallback;
    events.process       = ProcessCallback;
    return events;
}();

bool AudioOutputPipeWire::OpenDevice()
{
    if (m_channels < 1 || m_channels > kMaxChannels)
    {
        LOG(VB_GENERAL, LOG_ERR, LOC + QString("Unsupported number of channels: %1")
            .arg(m_channels));
        return false;
    }
    if (ToSpaFormat(m_outputFormat) == SPA_AUDIO_FORMAT_UNKNOWN)
    {
        LOG(VB_GENERAL, LOG_ERR, LOC + QString("Unsupported sample format: %1")
            .arg(AudioOutputSettings::FormatToString(m_outputFormat)));
        return false;
    }

    // PipeWire pulls complete frames, not MythTV-sized fragments.
    EnablePartialWrites();
    m_fragmentSize = static_cast<int>(TimeToBytes(kFragmentTime));
    m_soundcardBufferSize = static_cast<long>(TimeToBytes(kBufferTime));
    // This is only the most that can be used, see FillLimit.
    m_ring.assign(TimeToBytes(1s), 0);
    m_writePos = m_discardPos = m_readPos = 0;
    m_heardTime = 0;
    m_flushGeneration = m_heardGeneration = 0;
    m_requestSize = m_cycles = m_underruns = 0;
    m_stalled = false;
    m_lastUnderruns = 0;

    if (m_setInitialVol && ControlsStreamVolume())
    {
        bool pcm = gCoreContext->GetSetting("MixerControl", "PCM") == "PCM";
        m_volumes.fill(gCoreContext->GetNumSetting(
                           pcm ? "PCMMixerVolume" : "MasterMixerVolume", 80));
    }

    m_loop = pw_thread_loop_new("mythtv-audio", nullptr);
    if (!m_loop)
    {
        LOG(VB_GENERAL, LOG_ERR, LOC + QString("Can't create thread loop: %1")
            .arg(spa_strerror(-errno)));
        return false;
    }
    pw_thread_loop_lock(m_loop);
    bool ok = pw_thread_loop_start(m_loop) >= 0 && ConnectStream();
    if (ok)
    {
        // Normally the stream starts in a few milliseconds.
        timespec deadline {};
        pw_thread_loop_get_time(m_loop, &deadline, kServerTimeout.count());
        while (m_state == PW_STREAM_STATE_CONNECTING || m_state == PW_STREAM_STATE_PAUSED)
        {
            if (pw_thread_loop_timed_wait_full(m_loop, &deadline) < 0)
                break;
        }
        // A stream that exists but isn't running is waiting for its output.
        // Carry on, so that there is sound when, for example, the television
        // is turned on.
        if (m_state == PW_STREAM_STATE_PAUSED)
        {
            LOG(VB_GENERAL, LOG_WARNING, LOC + QString("Waiting for output '%1'")
                .arg(Target().isEmpty() ? "default" : Target()));
        }
        ok = m_state == PW_STREAM_STATE_PAUSED || m_state == PW_STREAM_STATE_STREAMING;
        if (!ok)
            LOG(VB_GENERAL, LOG_ERR, LOC + "Can't start the stream");
    }
    pw_thread_loop_unlock(m_loop);

    if (!ok)
        CloseDevice();
    return ok;
}

void AudioOutputPipeWire::CloseDevice()
{
    if (!m_loop)
        return;
    pw_thread_loop_lock(m_loop);
    DestroyStream();
    pw_thread_loop_unlock(m_loop);
    pw_thread_loop_stop(m_loop);
    pw_thread_loop_destroy(m_loop);
    m_loop = nullptr;
}

bool AudioOutputPipeWire::ConnectStream()
{
    const QString target = Target();
    const auto rate = static_cast<uint32_t>(m_sampleRate);

    m_lastConnect = clock::now();

    pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE,         "Audio",
        PW_KEY_MEDIA_CATEGORY,     "Playback",
        PW_KEY_MEDIA_ROLE,         m_source == AUDIOOUTPUT_MUSIC ? "Music" : "Movie",
        PW_KEY_APP_NAME,           "MythTV",
        PW_KEY_APP_ICON_NAME,      "mythtv",
        PW_KEY_NODE_NAME,          "mythtv",
        PW_KEY_NODE_DESCRIPTION,   "MythTV",
        // Wait for an output instead of failing if there isn't one.
        "node.linger",             "true",
        nullptr);
    if (!props)
        return false;
    // Ask for small enough requests, and for the device to be switched to
    // this rate if the server is configured to allow it.
    pw_properties_setf(props, PW_KEY_NODE_LATENCY, "%d/%u",
                       m_fragmentSize / m_outputBytesPerFrame, rate);
    pw_properties_setf(props, PW_KEY_NODE_RATE, "1/%u", rate);
    if (ControlsStreamVolume())
    {
        // Otherwise restoring the volume races with setting it from here.
        pw_properties_set(props, "state.restore-props", "false");
    }
    // The initial capabilities were read from the configured/default sink,
    // not a previously saved per-application target.
    pw_properties_set(props, "state.restore-target", "false");
    if (!target.isEmpty())
    {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, target.toUtf8().constData());
        pw_properties_set(props, "node.dont-fallback", "true");
        pw_properties_set(props, "node.dont-move", "true");
        pw_properties_set(props, "node.follow-default-target", "false");
    }
    else
    {
        const QString &route = m_routingOverride[IsDigital() && m_discreteDigital ? 1 : 0];
        if (!route.isEmpty())
            pw_properties_set(props, PW_KEY_TARGET_OBJECT, route.toUtf8().constData());
    }

    // The stream takes ownership of the properties.
    m_stream = pw_stream_new_simple(pw_thread_loop_get_loop(m_loop), "MythTV playback",
                                    props, &kStreamEvents, this);
    if (!m_stream)
    {
        LOG(VB_GENERAL, LOG_ERR, LOC + QString("Can't create stream: %1")
            .arg(spa_strerror(-errno)));
        return false;
    }

    // PipeWire silently ignores a format that isn't properly aligned.
    alignas(8) std::array<uint8_t,1024> buffer {};
    spa_pod_builder builder {};
    spa_pod_builder_init(&builder, buffer.data(), buffer.size());
    std::array<const spa_pod*,1> params {};
    unsigned int flags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
        PW_STREAM_FLAG_RT_PROCESS;
    if (IsDigital())
    {
        spa_audio_info_iec958 info {};
        info.rate = rate;
        switch (m_enc ? AV_CODEC_ID_AC3 : m_codec)
        {
            case AV_CODEC_ID_AC3:    info.codec = SPA_AUDIO_IEC958_CODEC_AC3;    break;
            case AV_CODEC_ID_EAC3:   info.codec = SPA_AUDIO_IEC958_CODEC_EAC3;   break;
            case AV_CODEC_ID_TRUEHD: info.codec = SPA_AUDIO_IEC958_CODEC_TRUEHD; break;
            case AV_CODEC_ID_DTS:
                info.codec = (m_channels == 8) ? SPA_AUDIO_IEC958_CODEC_DTSHD
                                               : SPA_AUDIO_IEC958_CODEC_DTS;
                break;
            default:
                LOG(VB_GENERAL, LOG_ERR, LOC + QString("Can't pass through codec %1")
                    .arg(avcodec_get_name(m_codec)));
                return false;
        }
        params[0] = spa_format_audio_iec958_build(&builder, SPA_PARAM_EnumFormat, &info);
        // This can't be mixed with anything else
        flags |= PW_STREAM_FLAG_EXCLUSIVE;
    }
    else
    {
        spa_audio_info_raw info {};
        info.format   = ToSpaFormat(m_outputFormat);
        info.rate     = rate;
        info.channels = m_channels;
        SetPositions(info);
        params[0] = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info);
    }

    m_state = PW_STREAM_STATE_CONNECTING;
    int err = pw_stream_connect(m_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                                static_cast<pw_stream_flags>(flags),
                                params.data(), params.size());
    if (err < 0)
    {
        m_state = PW_STREAM_STATE_ERROR;
        LOG(VB_GENERAL, LOG_ERR, LOC + QString("Can't connect stream: %1")
            .arg(spa_strerror(err)));
        return false;
    }
    return true;
}

void AudioOutputPipeWire::DestroyStream()
{
    if (!m_stream)
        return;
    // Process won't be called once this returns.
    pw_stream_destroy(m_stream);
    m_stream = nullptr;
    m_streamNode = PW_ID_ANY;
    m_state = PW_STREAM_STATE_UNCONNECTED;
}

void AudioOutputPipeWire::StateChangedCallback(void *arg, enum pw_stream_state /*old*/,
                                               enum pw_stream_state state, const char *error)
{
    static_cast<AudioOutputPipeWire*>(arg)->StateChanged(state, error);
}

void AudioOutputPipeWire::StateChanged(enum pw_stream_state state, const char *error)
{
    LOG(VB_AUDIO, LOG_INFO, LOC + QString("Stream is %1")
        .arg(pw_stream_state_as_string(state)));
    if (error)
        LOG(VB_GENERAL, LOG_ERR, LOC + QString("Stream error: %1").arg(error));
    m_state = state;
    if (m_stream && (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING))
        m_streamNode = pw_stream_get_node_id(m_stream);
    else
        m_streamNode = PW_ID_ANY;
    // The volume can't be set before the stream is created on the server.
    if (m_stream && state == PW_STREAM_STATE_STREAMING)
        ApplyVolume();
    pw_thread_loop_signal(m_loop, false);
}

//////////////////////////////////////////////////////////////////////////////
// Playing audio
//////////////////////////////////////////////////////////////////////////////

std::chrono::nanoseconds AudioOutputPipeWire::BytesToTime(uint64_t bytes) const
{
    return std::chrono::nanoseconds(bytes / m_outputBytesPerFrame *
                                    std::nano::den / m_sampleRate);
}

/// Convert to bytes.  The result is always a whole number of frames.
uint64_t AudioOutputPipeWire::TimeToBytes(std::chrono::nanoseconds time) const
{
    return static_cast<uint64_t>(time.count()) * m_sampleRate / std::nano::den *
        m_outputBytesPerFrame;
}

void AudioOutputPipeWire::ProcessCallback(void *arg)
{
    static_cast<AudioOutputPipeWire*>(arg)->Process();
}

/**
 * Give PipeWire the next block of audio.
 *
 * This is called from a real time thread.  Don't do anything that can block.
 */
void AudioOutputPipeWire::Process()
{
    pw_buffer *pwbuf = pw_stream_dequeue_buffer(m_stream);
    if (!pwbuf)
        return;
    spa_data &data = pwbuf->buffer->datas[0];
    if (!data.data)
    {
        pw_stream_queue_buffer(m_stream, pwbuf);
        return;
    }

    const auto frameSize = static_cast<uint64_t>(m_outputBytesPerFrame);
    uint64_t frames = data.maxsize / frameSize;
    if (pwbuf->requested > 0)
        frames = std::min(frames, pwbuf->requested);
    const uint64_t wanted = frames * frameSize;

    const uint32_t generation = m_flushGeneration;
    const uint64_t start = std::max(m_readPos.load(), m_discardPos.load());
    const uint64_t copied = std::min(m_writePos.load() - start, wanted);
    auto *dest = static_cast<unsigned char*>(data.data);
    if (m_silent)
    {
        memset(dest, m_outputFormat == FORMAT_U8 ? 0x80 : 0, copied);
    }
    else if (copied > 0)
    {
        const uint64_t offset = start % m_ring.size();
        const uint64_t first = std::min(copied, m_ring.size() - offset);
        memcpy(dest, &m_ring[offset], first);
        memcpy(dest + first, m_ring.data(), copied - first);
    }
    if (copied < wanted)
    {
        memset(dest + copied, m_outputFormat == FORMAT_U8 ? 0x80 : 0, wanted - copied);
        // Only count the first of a series
        if (copied > 0)
            m_underruns++;
    }

    data.chunk->offset = 0;
    data.chunk->stride = static_cast<int32_t>(frameSize);
    data.chunk->size   = static_cast<uint32_t>(wanted);
    pwbuf->size = frames;
    pw_stream_queue_buffer(m_stream, pwbuf);

    // Work out when the end of this audio will be heard.  This includes
    // everything that is queued in the stream, held by the resampler, waiting
    // in the device's buffer, and any latency reported by the device itself.
    int64_t heard = m_heardTime;
    if (copied > 0)
    {
        pw_time time {};
        pw_stream_get_time_n(m_stream, &time, sizeof(time));
        int64_t delay = 0;
        if (time.rate.denom > 0)
            delay = time.delay * std::nano::den * time.rate.num / time.rate.denom;
        const auto queued = static_cast<int64_t>(time.queued + time.buffered);
        const auto silence = static_cast<int64_t>((wanted - copied) / frameSize);
        heard = time.now + std::max<int64_t>(delay, 0) +
            ((queued - silence) * std::nano::den / m_sampleRate);
    }

    m_sequence++;
    m_readPos = start + copied;
    m_heardTime = heard;
    if (copied > 0)
        m_heardGeneration = generation;
    m_sequence++;

    m_requestSize = static_cast<uint32_t>(wanted);
    m_cycles++;
}

/**
 * How full to keep the ring buffer.
 *
 * PipeWire takes one block at a time, and the size of the block depends upon
 * the device and on any other programs that are playing audio.
 */
size_t AudioOutputPipeWire::FillLimit() const
{
    size_t limit = std::max<size_t>(m_soundcardBufferSize,
                                    (2 * static_cast<size_t>(m_requestSize)) + m_fragmentSize);
    return std::min(limit, m_ring.size());
}

void AudioOutputPipeWire::CopyToRing(const unsigned char *data, size_t size)
{
    const uint64_t pos = m_writePos;
    const size_t offset = pos % m_ring.size();
    const size_t first = std::min(size, m_ring.size() - offset);
    memcpy(&m_ring[offset], data, first);
    memcpy(m_ring.data(), data + first, size - first);
    m_writePos = pos + size;
}

void AudioOutputPipeWire::WriteAudio(unsigned char *aubuf, int size)
{
    if (!m_loop || size <= 0 || IsDiscardPending())
        return;

    const uint32_t underruns = m_underruns;
    if (underruns != m_lastUnderruns)
    {
        LOG(VB_AUDIO, LOG_INFO, LOC + QString("%1 underrun(s)")
            .arg(underruns - m_lastUnderruns));
        m_lastUnderruns = underruns;
    }

    if (m_stalled)
    {
        if (m_cycles == m_stalledCycle)
        {
            WriteStalled(size);
            return;
        }
        LOG(VB_GENERAL, LOG_INFO, LOC + "Playback has resumed");
        m_stalled = false;
    }

    // Wait until all of it fits.  The base class counts this audio until this
    // function returns, so anything written before waiting is counted twice.
    const auto bytes = static_cast<size_t>(size);
    uint32_t cycle = m_cycles;
    auto lastCycle = clock::now();
    // Discarded audio can't be overwritten until the reader has skipped it
    while (m_writePos - m_readPos + bytes > FillLimit())
    {
        if (m_killAudio || IsDiscardPending())
            return;
        const auto now = clock::now();
        if (cycle != m_cycles)
        {
            cycle = m_cycles;
            lastCycle = now;
        }
        else if (now - lastCycle > kStallTime)
        {
            LOG(VB_GENERAL, LOG_WARNING, LOC +
                "Playback has stopped. Discarding audio until it resumes");
            m_stalled = true;
            m_stalledCycle = cycle;
            m_discardPos = m_writePos.load();
            m_flushGeneration++;
            return;
        }

        // The reader is a real time thread, so poll instead of having it
        // signal this one.
        std::this_thread::sleep_for(2ms);
    }
    if (!IsDiscardPending())
        CopyToRing(aubuf, bytes);
}

/**
 * Handle audio when it isn't being played.
 *
 * This happens if the output is unplugged or turned off, or if the PipeWire
 * server has been restarted.  Discard audio at the rate it would have been
 * played, so that video continues and is still in sync if the output returns.
 */
void AudioOutputPipeWire::WriteStalled(int size)
{
    const auto start = clock::now();
    const pw_stream_state state = m_state;
    if ((state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) &&
        start - m_lastConnect > kReconnectTime)
    {
        LOG(VB_GENERAL, LOG_INFO, LOC + "Reconnecting to the server");
        pw_thread_loop_lock(m_loop);
        DestroyStream();
        ConnectStream();
        pw_thread_loop_unlock(m_loop);
    }
    std::this_thread::sleep_until(start + BytesToTime(size));
}

/// Called with writes blocked, so only the reader can be running.
void AudioOutputPipeWire::DiscardDeviceAudio()
{
    m_discardPos = m_writePos.load();
    m_flushGeneration++;
    if (!m_loop)
        return;

    // Flush the stream queue and converter, not audio already delivered to
    // the downstream device. The data-loop flush is serialized with Process.
    pw_thread_loop_lock(m_loop);
    if (m_stream && (m_state == PW_STREAM_STATE_STREAMING ||
                     m_state == PW_STREAM_STATE_PAUSED))
    {
        int err = pw_stream_flush(m_stream, false);
        if (err < 0)
            LOG(VB_GENERAL, LOG_WARNING, LOC + QString("Stream flush failed: %1")
                .arg(spa_strerror(err)));
    }
    pw_thread_loop_unlock(m_loop);
}

int AudioOutputPipeWire::GetBufferedOnSoundcard() const
{
    if (m_ring.empty() || m_outputBytesPerFrame <= 0)
        return 0;

    // Get a matching pair of values.  Otherwise a block could be counted
    // twice or not at all.
    uint64_t readPos = 0;
    int64_t heard = 0;
    uint32_t generation = 0;
    bool matched = false;
    while (!matched)
    {
        const uint32_t before = m_sequence;
        readPos = m_readPos;
        heard = m_heardTime;
        generation = m_heardGeneration;
        matched = (before & 1) == 0 && before == m_sequence;
        if (!matched)
            std::this_thread::yield();
    }

    const uint64_t writePos = m_writePos;
    readPos = std::max(readPos, m_discardPos.load());
    uint64_t bytes = (writePos > readPos) ? writePos - readPos : 0;
    const std::chrono::nanoseconds delay =
        std::chrono::nanoseconds(heard) - clock::now().time_since_epoch();
    if (generation == m_flushGeneration && delay > 0ns)
        bytes += TimeToBytes(delay);
    return static_cast<int>(std::min<uint64_t>(bytes, std::numeric_limits<int>::max()));
}

void AudioOutputPipeWire::Drain()
{
    if (m_outputBytesPerFrame <= 0 || m_sampleRate <= 0 || m_killAudio)
        return;
    if (m_pauseAudio)
    {
        AudioOutputBase::Drain();
        return;
    }

    // The producer won't send any more audio. Wait for the main buffer,
    // including the in-progress write, to reach the device ring. Allow
    // a short final carrier fragment even for compressed passthrough.
    SetDrainPending(true);
    const auto bytes = static_cast<uint64_t>(std::max(audioready(), 0)) +
        static_cast<uint64_t>(GetBufferedOnSoundcard());
    const auto deadline = clock::now() + BytesToTime(bytes) + kStallTime + 1s;
    while (!m_pauseAudio && !m_killAudio && clock::now() < deadline && audioready() > 0)
        std::this_thread::sleep_for(1ms);
    SetDrainPending(false);

    // The last write might have added more audio while we were waiting.
    // Only start the device drain timeout after it has completed.
    const auto deviceDeadline = clock::now() +
        BytesToTime(GetBufferedOnSoundcard()) + kStallTime;
    while (!m_pauseAudio && !m_killAudio && clock::now() < deviceDeadline &&
           GetBufferedOnSoundcard() > 0)
        std::this_thread::sleep_for(1ms);

    if (m_pauseAudio)
        AudioOutputBase::Drain();
}

//////////////////////////////////////////////////////////////////////////////
// Volume
//////////////////////////////////////////////////////////////////////////////

int AudioOutputPipeWire::GetVolumeChannel(int channel) const
{
    if (channel < 0 || channel >= kMaxChannels)
        return 0;
    return m_volumes.at(channel);
}

/**
 * Set the volume of this stream.
 *
 * The volume of the device belongs to the session manager, so this is used
 * for the "Master" mixer control as well as for "PCM".
 */
void AudioOutputPipeWire::SetVolumeChannel(int channel, int volume)
{
    if (channel < 0 || channel >= kMaxChannels)
        return;
    if (m_loop)
        pw_thread_loop_lock(m_loop);
    m_volumes.at(channel) = std::clamp(volume, 0, 100);
    // MythTV can still mute when the volume is controlled from outside.
    m_silent = !m_internalVol && !IsDigital() && m_volumes[0] == 0;
    if (m_stream && m_state == PW_STREAM_STATE_STREAMING)
        ApplyVolume();
    if (m_loop)
        pw_thread_loop_unlock(m_loop);
}

void AudioOutputPipeWire::ApplyVolume()
{
    // Changing compressed audio would corrupt it
    if (IsDigital())
        return;

    // Either the base class changes the volume of the samples, in which case
    // doing it here would apply it twice, or it is controlled from outside
    // MythTV.
    if (!ControlsStreamVolume())
        return;

    // Use the same scale as PulseAudio and the desktop's volume control
    std::array<float,kMaxChannels> values {};
    std::ranges::transform(m_volumes, values.begin(), [](int volume)
        { return std::pow(static_cast<float>(volume) / 100.0F, 3.0F); });
    pw_stream_set_control(m_stream, SPA_PROP_channelVolumes, m_channels, values.data(), 0);
}

/* vim: set expandtab tabstop=4 shiftwidth=4: */
