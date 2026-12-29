// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#include "nst/nst_catalogue.hpp"
#include "tal_nst.hpp"

#include <signal.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <phosphor-logging/lg2.hpp>
#include <sdeventplus/clock.hpp>
#include <sdeventplus/event.hpp>
#include <sdeventplus/source/io.hpp>
#include <sdeventplus/utility/timer.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <map>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>

namespace tal
{

// The public enums in tal.hpp are converted to the knob core's by value
// (static_cast); these pin the values so a reordering cannot change what
// reaches the wire through nst_knobs::toNstKnobType/toActuationStatus.
// ::nst::KnobType is compared at its wire width; tal::nst::KnobStatus and Tier
// are not wire fields (CG3) and are compared as plain integers.
static_assert(static_cast<uint16_t>(tal::nst::KnobType::CPUPower) ==
              static_cast<uint16_t>(nst_knobs::KnobType::CPUPower));
static_assert(static_cast<uint16_t>(tal::nst::KnobType::GPUPower) ==
              static_cast<uint16_t>(nst_knobs::KnobType::GPUPower));
static_assert(static_cast<int>(tal::nst::KnobStatus::Ok) ==
              static_cast<int>(nst_knobs::Status::Ok));
static_assert(static_cast<int>(tal::nst::KnobStatus::InvalidValue) ==
              static_cast<int>(nst_knobs::Status::InvalidValue));
static_assert(static_cast<int>(tal::nst::KnobStatus::Failed) ==
              static_cast<int>(nst_knobs::Status::Failed));
static_assert(static_cast<int>(tal::nst::KnobStatus::Unsupported) ==
              static_cast<int>(nst_knobs::Status::Unsupported));
static_assert(static_cast<int>(tal::nst::KnobStatus::InvalidKnob) ==
              static_cast<int>(nst_knobs::Status::InvalidKnob));
static_assert(static_cast<int>(tal::nst::KnobStatus::Timeout) ==
              static_cast<int>(nst_knobs::Status::Timeout));
static_assert(static_cast<int>(Identity::Tier::DeviceUuid) ==
              static_cast<int>(nst_identity::Tier::DeviceUuid));
static_assert(static_cast<int>(Identity::Tier::FruSerial) ==
              static_cast<int>(nst_identity::Tier::FruSerial));
static_assert(static_cast<int>(Identity::Tier::Composed) ==
              static_cast<int>(nst_identity::Tier::Composed));
static_assert(static_cast<int>(Identity::Tier::Synthetic) ==
              static_cast<int>(nst_identity::Tier::Synthetic));

#ifndef NST_CATALOGUE_PATH
#define NST_CATALOGUE_PATH "/usr/share/nst/schemas/nvidia-5703.schemadb.bin"
#endif

namespace
{
using MonoTimer = sdeventplus::utility::Timer<sdeventplus::ClockId::Monotonic>;
} // namespace

static const char* failName(size_t kind)
{
    static constexpr std::array<const char*, 7> names{
        "AddValue", "DispatchRejected", "DispatchThrew", "Manifest",
        "Config",   "Registration",     "Settings"};
    return kind < names.size() ? names[kind] : "?";
}

// ------------------------------------------------------------------ Channel

/** The two libnst actuation calls over the module's instance (worker thread
 *  or the library's actuation thread, both tolerated by the library). */
class NstModule::Channel : public nst_knobs::Channel
{
  public:
    explicit Channel(NstModule& owner) : owner_(owner) {}
    void setKnobs(::nst::Device& device, ::nst::KnobType type,
                  std::vector<::nst::DeviceLocator> locators,
                  ::nst::PowerKnobCallback callback) override
    {
        device.SetPowerKnobs(type, std::move(locators), std::move(callback));
    }
    void setEndpoint(const std::string& url) override
    {
        if (!owner_.nst_)
        {
            throw std::runtime_error("no libnst instance");
        }
        owner_.nst_->SetConfig(::nst::ConfigKey::ACTUATION_ENDPOINT_URL, url);
    }

  private:
    NstModule& owner_;
};

// ------------------------------------------------------------------ Worker

/** The module's event-loop thread: owns the sd_event loop, the eventfd that
 *  other threads write to wake it, the timers and the settings source. */
class NstModule::Worker
{
  public:
    Worker(NstModule& owner, nst_settings::Source* settings) :
        owner_(owner), settings_(settings)
    {
        fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (fd_ < 0)
        {
            throw std::runtime_error("eventfd failed");
        }
    }
    ~Worker()
    {
        stop();
        if (fd_ >= 0)
        {
            ::close(fd_);
        }
    }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    /** Start the loop thread and return at once. Jobs posted before the
     *  loop runs wait in the queue; the eventfd already carries their wake. */
    void start()
    {
        thread_ = std::thread([this] { run(); });
    }

    void stop()
    {
        if (!thread_.joinable())
        {
            return;
        }
        post([this] { exitRequested_ = true; });
        thread_.join();
    }

    /** Any thread: run a job on the loop. */
    void post(std::function<void()> job)
    {
        {
            std::lock_guard<std::mutex> lock(jobMutex_);
            jobs_.push_back(std::move(job));
        }
        wake();
    }

    /** Any thread: wake the loop (values queued). */
    void wake() noexcept
    {
        const uint64_t one = 1;
        [[maybe_unused]] const ssize_t n = ::write(fd_, &one, sizeof(one));
    }

    /** The debounce of a manifest change: a pending one is kept, so a
     *  burst of changes is handled once, `delay` after the first. */
    void armManifest(std::chrono::milliseconds delay)
    {
        if (manifestTimer_ && !manifestTimer_->isEnabled())
        {
            manifestTimer_->restartOnce(delay);
        }
    }
    /** Disarms the debounce; true when it was pending. */
    bool cancelManifest()
    {
        if (!manifestTimer_ || !manifestTimer_->isEnabled())
        {
            return false;
        }
        manifestTimer_->setEnabled(false);
        return true;
    }
    /** One shot: the next part of a manifest round, or the next round; a
     *  new delay replaces a pending one. */
    void armManifestRound(std::chrono::milliseconds delay)
    {
        if (manifestRoundTimer_)
        {
            manifestRoundTimer_->restartOnce(delay);
        }
    }
    /** Disarms the round timer; true when it was pending. */
    bool cancelManifestRound()
    {
        if (!manifestRoundTimer_ || !manifestRoundTimer_->isEnabled())
        {
            return false;
        }
        manifestRoundTimer_->setEnabled(false);
        return true;
    }
    void armDispatch(std::chrono::milliseconds delay)
    {
        if (dispatchTimer_ && !dispatchTimer_->isEnabled())
        {
            dispatchTimer_->restartOnce(delay);
        }
    }
    void armSettingsRetry(std::chrono::milliseconds delay)
    {
        if (settingsTimer_)
        {
            settingsTimer_->restartOnce(delay);
        }
    }
    /** One shot, armed when streaming is suspended; a new delay replaces a
     *  pending one. */
    void armRecovery(std::chrono::milliseconds delay)
    {
        if (recoveryTimer_)
        {
            recoveryTimer_->restartOnce(delay);
        }
    }
    void cancelRecovery()
    {
        if (recoveryTimer_)
        {
            recoveryTimer_->setEnabled(false);
        }
    }
    /** Worker thread: the attached settings source, null when there is none
     *  or it could not attach. */
    nst_settings::Source* settings() const noexcept
    {
        return settings_;
    }
    /** Worker thread: true once the shutdown job has run. */
    bool stopping() const noexcept
    {
        return exitRequested_;
    }

  private:
    void run()
    {
        // The user signals are the producer's: pldmd takes SIGUSR1 as its
        // flight-recorder trigger, and a process-directed signal lands on
        // any thread that does not block it, where the default action ends
        // the process. Blocked here, on the worker itself, so no daemon has
        // to arrange its mask before the module starts.
        sigset_t userSignals;
        sigemptyset(&userSignals);
        sigaddset(&userSignals, SIGUSR1);
        sigaddset(&userSignals, SIGUSR2);
        pthread_sigmask(SIG_BLOCK, &userSignals, nullptr);
        try
        {
            auto event = sdeventplus::Event::get_new();
            sdeventplus::source::IO io(
                event, fd_, EPOLLIN,
                [this](sdeventplus::source::IO&, int, uint32_t) { drain(); });
            manifestTimer_ = std::make_unique<MonoTimer>(
                event, [this](MonoTimer&) { owner_.workerManifestChanged(); });
            manifestRoundTimer_ = std::make_unique<MonoTimer>(
                event,
                [this](MonoTimer&) { owner_.workerManifestRoundTimer(); });
            dispatchTimer_ = std::make_unique<MonoTimer>(
                event, [this](MonoTimer&) { owner_.workerDispatch(); });
            settingsTimer_ = std::make_unique<MonoTimer>(
                event, [this](MonoTimer&) { owner_.workerSettingsRead(); });
            recoveryTimer_ = std::make_unique<MonoTimer>(
                event, [this](MonoTimer&) { owner_.workerRecover(); });
            if (settings_ != nullptr)
            {
                try
                {
                    settings_->attach(event.get(),
                                      [this] { owner_.workerSettingsRead(); });
                }
                catch (const std::exception& e)
                {
                    settings_->detach();
                    settings_ = nullptr;
                    lg2::error("NST: settings bus unavailable: {ERR}", "ERR",
                               e.what());
                }
            }
            while (!exitRequested_)
            {
                event.run(std::nullopt);
                // Every handler ran on this thread; whatever it changed is
                // visible to the other threads before the next wait.
                owner_.publishState();
            }
            // Orderly teardown on the loop thread: the library must be
            // released where it was used.
            owner_.workerApplyConfig(false, "", "");
            if (settings_ != nullptr)
            {
                settings_->detach(); // cancels a read in flight
                settings_ = nullptr;
            }
            manifestTimer_.reset();
            manifestRoundTimer_.reset();
            dispatchTimer_.reset();
            settingsTimer_.reset();
            recoveryTimer_.reset();
            {
                // Before the library: its callback holds the registry. Under
                // the lock: knobCounters() may be taking a reference.
                std::lock_guard<std::mutex> lock(owner_.mutex_);
                owner_.knobs_.reset();
            }
            owner_.channel_.reset();
            owner_.nst_.reset();
            owner_.libraryLost_ = true; // the read-out says LibraryLost
            owner_.publishState();
        }
        catch (const std::exception& e)
        {
            lg2::error("NST: worker loop ended: {ERR}", "ERR", e.what());
        }
    }

    void drain()
    {
        uint64_t count = 0;
        [[maybe_unused]] const ssize_t n = ::read(fd_, &count, sizeof(count));
        std::deque<std::function<void()>> jobs;
        {
            std::lock_guard<std::mutex> lock(jobMutex_);
            jobs.swap(jobs_);
        }
        for (auto& job : jobs)
        {
            try
            {
                job();
            }
            catch (const std::exception& e)
            {
                lg2::error("NST: worker job threw: {ERR}", "ERR", e.what());
            }
        }
        owner_.workerDrain();
    }

    NstModule& owner_;
    nst_settings::Source* settings_; // owned by the module
    int fd_ = -1;
    std::thread thread_;
    std::mutex jobMutex_;
    std::deque<std::function<void()>> jobs_;
    std::atomic<bool> exitRequested_{false};
    std::unique_ptr<MonoTimer> manifestTimer_;
    std::unique_ptr<MonoTimer> manifestRoundTimer_;
    std::unique_ptr<MonoTimer> dispatchTimer_;
    std::unique_ptr<MonoTimer> settingsTimer_;
    std::unique_ptr<MonoTimer> recoveryTimer_;
};

// -------------------------------------------------------------- lifecycle

NstModule::NstModule() :
    NstModule(std::filesystem::path{NST_CATALOGUE_PATH},
              nst_settings::makeSdbusSource())
{}

NstModule::NstModule(std::filesystem::path cataloguePath,
                     std::unique_ptr<nst_settings::Source> settings) :
    cataloguePath_(std::move(cataloguePath)), settings_(std::move(settings))
{}

NstModule::~NstModule()
{
    if (worker_)
    {
        // Join first: queued jobs and the teardown run on the loop while
        // worker_ is still valid; releases the library on its thread.
        worker_->stop();
    }
    worker_.reset();
}

bool NstModule::namespaceInit(const std::string& processName)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        processName_ = processName;
        catalogueState_ = CatalogueState::Loading;
    }
    try
    {
        worker_ = std::make_unique<Worker>(*this, settings_.get());
        worker_->start();
        {
            // Device detail handed over before the worker existed goes
            // first, so a device bound right after the catalog read
            // announces it in its first manifest.
            std::vector<std::pair<std::string, DescribedDetail>> described;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                described.swap(pendingDescribes_);
            }
            for (auto& [identity, detail] : described)
            {
                worker_->post([this, identity = std::move(identity),
                               detail = std::move(detail)] {
                    workerDescribeDevice(identity, detail);
                });
            }
        }
        // Everything below runs on the worker: the catalog read (file I/O
        // and parse), then the library. The caller returns at once; a
        // registration arriving meanwhile is held and mapped by the worker
        // after the read (workerLoadCatalogue).
        worker_->post([this] {
            workerLoadCatalogue();
            bool loaded = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                loaded = catalogueState_ == CatalogueState::Loaded;
            }
            if (!loaded)
            {
                publishState();
                return; // inert: no library, registrations count as unmapped
            }
            try
            {
                LibraryFactory factory;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    factory = libraryFactory_;
                }
                nst_ = factory ? factory() : ::nst::Nst::Create();
                if (!nst_)
                {
                    throw std::runtime_error(
                        "::nst::Nst::Create returned null");
                }
                nst_->SetConfig(::nst::ConfigKey::ACTIVE, false);
                nst_->SetConfig(::nst::ConfigKey::TELEMETRY_AUTO_SEND, false);
                {
                    // The database was read before the instance existed
                    // (workerLoadCatalogue runs first): attach it now, so
                    // Device::FindSensor and GetSensorManifestJson work.
                    std::shared_ptr<const ::nst::SchemaDatabase> db;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        db = catalogue_;
                    }
                    if (db)
                    {
                        nst_->SetSchemaDatabase(db);
                    }
                }
                channel_ = std::make_unique<Channel>(*this);
                auto knobs = std::make_shared<nst_knobs::KnobRegistry>(
                    *channel_, [this](std::function<void()> job) {
                    // Library actuation thread: hop onto the producer's loop
                    // (the poster a producer registered a knob with); Apply
                    // never runs on the library's thread.
                    tal::nst::LoopPost post;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        post = knobPost_;
                    }
                    if (!post)
                    {
                        throw std::runtime_error("no loop poster registered");
                    }
                    post(std::move(job));
                }, kApplyTimeout);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    knobs_ = std::move(knobs);
                }
                logLine(LogLevel::Info,
                        "libnst " + std::string{::nst::Nst::Version()} +
                            " ready for " + processName_ + ", inactive");
            }
            catch (const std::exception& e)
            {
                libraryFailed_ = true; // the read-out says LibraryLost
                failure(Fail::Config, std::string("create: ") + e.what());
            }
            publishState();
            workerSettingsRead();
        });
    }
    catch (const std::exception& e)
    {
        worker_.reset();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            catalogueState_ = CatalogueState::Unloaded;
        }
        lg2::error("NST: worker not started: {ERR}", "ERR", e.what());
        return false;
    }
    return true;
}

// ----------------------------------------------------------- caller side

uint32_t NstModule::sensorIdFor(uint32_t slot, uint32_t idOffset)
{
    const uint64_t id = (static_cast<uint64_t>(slot) << kSlotShift) + idOffset;
    return id > kWireMaxSensorId ? std::numeric_limits<uint32_t>::max()
                                 : static_cast<uint32_t>(id);
}

int32_t NstModule::wireSensorId(uint32_t sensorId)
{
    // api: ::nst::SensorInfo::sensor_id int32_t; wire: zapp.fbs
    // Reading.sensor_id int32 (pin 5d3df0df). Checked, not narrowed.
    if (sensorId > kWireMaxSensorId)
    {
        throw std::out_of_range("sensor id " + std::to_string(sensorId) +
                                " exceeds the int32 wire range");
    }
    return static_cast<int32_t>(sensorId);
}

namespace
{
std::mutex logSinkMutex;
NstModule::LogSink logSink; // tests only; empty = lg2

/** "0x%x" of a 32-bit id, as lg2::hex rendered it. */
std::string hex32(uint32_t v)
{
    char buf[2 + 8 + 1];
    std::snprintf(buf, sizeof(buf), "0x%x", v);
    return buf;
}
} // namespace

void NstModule::setLogSinkForTest(LogSink sink)
{
    std::lock_guard<std::mutex> lock(logSinkMutex);
    logSink = std::move(sink);
}

void NstModule::logLine(LogLevel level, std::string text) noexcept
{
    LogSink sink;
    {
        std::lock_guard<std::mutex> lock(logSinkMutex);
        sink = logSink;
    }
    try
    {
        if (sink)
        {
            sink(level == LogLevel::Error, text);
            return;
        }
        switch (level)
        {
            case LogLevel::Debug:
                lg2::debug("NST: {MSG}", "MSG", text);
                break;
            case LogLevel::Info:
                lg2::info("NST: {MSG}", "MSG", text);
                break;
            case LogLevel::Warning:
                lg2::warning("NST: {MSG}", "MSG", text);
                break;
            case LogLevel::Error:
                lg2::error("NST: {MSG}", "MSG", text);
                break;
        }
    }
    catch (...)
    {
        // a log line is never worth a failure
    }
}

void NstModule::emitLogs(const DeferredLogs& logs) noexcept
{
    for (const auto& l : logs)
    {
        logLine(l.error ? LogLevel::Error : LogLevel::Warning, l.text);
    }
}

bool NstModule::registerTelemetry(const std::string& devicePath,
                                  const std::string& interface,
                                  const std::string& propName,
                                  const SensorMeta& meta)
{
    const Key key{devicePath, interface, propName};
    DeferredLogs logs;
    bool accepted = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        switch (catalogueState_)
        {
            case CatalogueState::Loading:
                // The worker is still reading the catalog: hold the
                // request and map it there once the catalog is in. The
                // caller never waits for the file.
                if (const auto held = pendingIndex_.find(key);
                    held != pendingIndex_.end())
                {
                    pendingTelemetry_[held->second] = PendingTelemetry{key,
                                                                       meta};
                }
                else
                {
                    pendingIndex_[key] = pendingTelemetry_.size();
                    pendingTelemetry_.push_back(PendingTelemetry{key, meta});
                }
                ++counters_.acceptedBeforeCatalogue;
                accepted = true;
                break;
            case CatalogueState::Unloaded:
            case CatalogueState::Missing:
                ++counters_.unmapped;
                break;
            case CatalogueState::Loaded:
                accepted = mapTelemetryLocked(key, meta, logs);
                break;
        }
    }
    emitLogs(logs);
    return accepted;
}

bool NstModule::mapTelemetryLocked(const Key& key, const SensorMeta& meta,
                                   DeferredLogs& logs)
{
    const auto& [devicePath, interface, propName] = key;
    std::shared_ptr<Registration> reg;
    {
        // The schema comes from the generated header (same build as this
        // module); the sensor row from libnst's schema database (the
        // compiled catalog the image installs).
        const tal::nst::SchemaInfo* schema =
            tal::nst_catalogue::schemaInfo(meta.definition.schemaId);
        if (schema == nullptr)
        {
            ++counters_.unmapped;
            logs.push_back(
                {false, devicePath + " " + propName + ": schema " +
                            std::to_string(meta.definition.schemaId) +
                            " is not in catalogue " +
                            tal::nst_catalogue::revision()});
            return false;
        }
        // The producer's compiled-in catalog revision rides on the
        // tal::nst::Definition (contract v3 A.2) and is checked once per
        // process.
        checkRevisionLocked(meta.definition, logs);
        const std::string name =
            meta.definition.name != nullptr ? meta.definition.name : "";
        std::optional<::nst::SchemaSensor> sensor;
        if (!name.empty())
        {
            // api: ::nst::SchemaDatabase::FindSensor(iana, schema, instance
            // path, name); "" = the device's own sensors (slot 0 layout).
            // A retired row yields nullopt, like an unknown one.
            sensor = catalogue_->FindSensor(nst_identity::ianaNvidia,
                                            meta.definition.schemaId, "", name);
        }
        else
        {
            // Hand-written tal::nst::Definition without a name: find the active
            // row with this offset among the generated rows.
            for (const auto& row : tal::nst_catalogue::rows())
            {
                if (row.definition.schemaId == meta.definition.schemaId &&
                    row.definition.idOffset == meta.definition.idOffset)
                {
                    if (!row.active)
                    {
                        ++counters_.deferred;
                        return false;
                    }
                    sensor = catalogue_->FindSensor(nst_identity::ianaNvidia,
                                                    meta.definition.schemaId,
                                                    "", row.definition.name);
                    break;
                }
            }
        }
        if (!sensor)
        {
            ++counters_.unmapped;
            logs.push_back(
                {false,
                 devicePath + " " + propName + ": definition " +
                     std::to_string(meta.definition.schemaId) + "/" +
                     std::to_string(meta.definition.idOffset) + " \"" + name +
                     "\" not in the loaded schema database (unknown or retired)"});
            return false;
        }
        if (sensor->sensor_id < 0 || static_cast<uint32_t>(sensor->sensor_id) !=
                                         meta.definition.idOffset)
        {
            // The generated constants and the installed database disagree:
            // a hot-swapped daemon or a stale .bin. Refuse rather than
            // stream a sensor under an id the producer did not mean.
            ++counters_.unmapped;
            logs.push_back({true, devicePath + " " + propName +
                                      ": catalogue offset " +
                                      std::to_string(meta.definition.idOffset) +
                                      " but the schema database resolves \"" +
                                      name + "\" to sensor id " +
                                      std::to_string(sensor->sensor_id) +
                                      "; not streamed"});
            return false;
        }
        if (meta.identity.value.empty())
        {
            ++counters_.identityRefused;
            return false;
        }
        const auto deviceId = deviceIds_.claim(meta.identity.value);
        if (!deviceId)
        {
            ++counters_.identityRefused;
            logs.push_back(
                {true, devicePath +
                           ": device identity collides with another device"});
            return false;
        }
        if (meta.slot > kMaxSlot)
        {
            // Design cap L9 (kMaxSlot), checked before the shift.
            ++counters_.unmapped;
            logs.push_back({false, devicePath + " " + propName + ": slot " +
                                       std::to_string(meta.slot) +
                                       " exceeds the id layout maximum " +
                                       std::to_string(kMaxSlot) +
                                       "; not streamed"});
            return false;
        }
        if (meta.definition.idOffset > kMaxSensorId)
        {
            // The database admits any positive int32 offset; the id layout
            // (design cap L9) does not, so refuse before the add.
            ++counters_.unmapped;
            logs.push_back(
                {false, devicePath + " " + propName + ": id offset " +
                            std::to_string(meta.definition.idOffset) +
                            " exceeds the id layout maximum " +
                            std::to_string(kMaxSensorId) + "; not streamed"});
            return false;
        }
        const uint32_t sensorId = sensorIdFor(meta.slot,
                                              meta.definition.idOffset);
        if (sensorId > kMaxSensorId)
        {
            // Design cap L9 (kMaxSensorId = 0xFFFF), not a wire width: the
            // wire carries int32 (zapp.fbs Reading.sensor_id, pin 5d3df0df).
            ++counters_.unmapped;
            logs.push_back({true, devicePath + ": sensor id " +
                                      std::to_string(sensorId) +
                                      " exceeds the id layout maximum " +
                                      std::to_string(kMaxSensorId)});
            return false;
        }
        const WireId wireId{schema->schemaId, *deviceId, sensorId};
        if (const auto owner = wireOwners_.find(wireId);
            owner != wireOwners_.end() && owner->second != key)
        {
            ++counters_.duplicateIdentity;
            char sid[2 + 8 + 1];
            std::snprintf(sid, sizeof(sid), "0x%x", schema->schemaId);
            logs.push_back(
                {false, devicePath + " " + interface + " " + propName +
                            " refused: wire identity schema " + sid +
                            " device " + nst_identity::deviceIdHex(*deviceId) +
                            " sensor " + std::to_string(sensorId) +
                            " is already registered by " +
                            std::get<0>(owner->second) + " " +
                            std::get<1>(owner->second) + " " +
                            std::get<2>(owner->second)});
            return false;
        }
        reg = std::make_shared<Registration>();
        reg->meta = meta;
        reg->deviceId = *deviceId;
        reg->sensorId = sensorId;
        reg->schema = schema;
        reg->unit = sensor->unit;
        reg->precision = sensor->precision;
        // The record's D-Bus property may be in a unit the wire does not
        // have (megahertz, nanoseconds; tal::nst::dbus_units, from
        // common/dbus_units.json).
        // When that unit converts to the unit of the row, every value of
        // this key is multiplied on its way to the library; when it does
        // not, the value is streamed as it is and that is said once.
        if (const auto* dbus = tal::nst_catalogue::dbusUnit(interface,
                                                            propName))
        {
            const auto* row = tal::nst_catalogue::row(meta.definition.schemaId,
                                                      meta.definition.idOffset);
            if (row != nullptr && row->pldmUnit == dbus->pldmUnit)
            {
                reg->scale = dbus->scale;
            }
            else
            {
                logs.push_back(
                    {false, devicePath + " " + interface + " " + propName +
                                ": the property is in " + dbus->unit +
                                ", which does not convert to the unit of \"" +
                                name + "\"; streamed without conversion"});
            }
        }
        if (auto old = registry_.find(key); old != registry_.end())
        {
            wireOwners_.erase(WireId{old->second->schema->schemaId,
                                     old->second->deviceId,
                                     old->second->sensorId});
            old->second->alive = false;
            if (worker_)
            {
                worker_->post([this, r = old->second] { workerUnregister(r); });
            }
        }
        registry_[key] = reg;
        wireOwners_[wireId] = key;
        refusedKeys_.erase(key);
        ++counters_.registered;
        // Queued while the lock is held: the worker then sees registrations
        // and removals in the order the wire identities changed hands, so a
        // removal can never land on a sensor another key has since taken.
        if (worker_)
        {
            worker_->post([this, reg] { workerRegister(reg); });
        }
    }
    return true;
}

/** Producer-thread containment: the caller-side entrances run their body
 *  through this so nothing (a libnst lookup, OpenSSL, an allocation) can
 *  propagate into the producer's loop; counted, never logged per call. */
template <typename Fn>
static void contained(std::mutex& mutex, NstModule::Counters& counters,
                      Fn&& fn) noexcept
{
    try
    {
        fn();
    }
    catch (...)
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++counters.callerExceptions;
    }
}

void NstModule::unregisterTelemetry(const std::string& devicePath,
                                    const std::string& interface,
                                    const std::string& propName) noexcept
{
    contained(mutex_, counters_, [&] {
        std::shared_ptr<Registration> reg;
        std::lock_guard<std::mutex> lock(mutex_);
        const KeyView key{devicePath, interface, propName};
        if (std::erase_if(pendingTelemetry_, [&](const PendingTelemetry& p) {
            return KeyLess::view(p.key) == key;
        }) != 0)
        {
            pendingIndex_.clear();
            for (size_t i = 0; i < pendingTelemetry_.size(); ++i)
            {
                pendingIndex_[pendingTelemetry_[i].key] = i;
            }
            return; // never mapped: nothing reached the worker
        }
        if (const auto refused = refusedKeys_.find(key);
            refused != refusedKeys_.end())
        {
            refusedKeys_.erase(refused);
        }
        const auto it = registry_.find(key);
        if (it == registry_.end())
        {
            return;
        }
        reg = it->second;
        reg->alive = false;
        wireOwners_.erase(
            WireId{reg->schema->schemaId, reg->deviceId, reg->sensorId});
        registry_.erase(it);
        ++counters_.unregistered;
        // Under the lock, before the identity is free for another key (see
        // registerTelemetry): the worker removes this sensor before it adds
        // the next owner of the same wire identity.
        if (worker_)
        {
            worker_->post([this, reg] { workerUnregister(reg); });
        }
    });
}

void NstModule::describeDevice(std::string_view identity,
                               const tal::nst::DeviceInfo& info) noexcept
{
    contained(mutex_, counters_, [&] {
        // Producer thread: copies under mutex_ and one worker post; the
        // library and D-Bus are touched by the worker only.
        std::lock_guard<std::mutex> lock(mutex_);
        if (identity.empty())
        {
            ++counters_.identityRefused;
            return;
        }
        ++counters_.devicesDescribed;
        std::string id(identity);
        DescribedDetail described{std::string(info.id),
                                  std::string(info.modelName),
                                  std::string(info.serialNumber)};
        if (worker_)
        {
            worker_->post(
                [this, id = std::move(id), described = std::move(described)] {
                workerDescribeDevice(id, described);
            });
        }
        else
        {
            pendingDescribes_.emplace_back(std::move(id), std::move(described));
        }
    });
}

int NstModule::updateTelemetry(
    const std::string& devicePath, const std::string& interface,
    const std::string& propName, std::vector<uint8_t>& /*rawData*/,
    const uint64_t timestamp, int rc,
    nv::sensor_aggregation::DbusVariantType& value,
    const std::string /*associatedEntityPath*/) noexcept
{
    contained(mutex_, counters_, [&] {
        std::shared_ptr<Registration> reg;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // A KeyView probe: no string is copied per call (N1).
            const auto it =
                registry_.find(KeyView{devicePath, interface, propName});
            if (it == registry_.end())
            {
                ++counters_.updatesUnregistered;
                return;
            }
            reg = it->second;
            if (rc != 0)
            {
                ++counters_.nanSkipped; // error reading: not forwarded
                return;
            }
            const auto v = toDouble(value);
            if (!v || std::isnan(*v))
            {
                ++counters_.nanSkipped;
                return;
            }
            // Lock-free readiness check (B11): the worker publishes the flag
            // with release after AcquireReading; reading itself is
            // worker-owned.
            if (!reg->streamable.load(std::memory_order_acquire))
            {
                ++counters_.updatesNotReady;
                return;
            }
            ++counters_.updates;
            if (!streaming_.load(std::memory_order_acquire))
            {
                return; // counted; nothing is queued and nobody is woken
            }
            std::lock_guard<std::mutex> qlock(queueMutex_);
            if (queue_.size() >= kQueueCapacity)
            {
                queue_.pop_front();
                ++counters_.updatesDropped;
            }
            queue_.push_back(Item{reg, *v, timestamp});
        }
        if (worker_)
        {
            worker_->wake();
        }
    });
    return 0;
}

void NstModule::updateAggregateTelemetry(
    std::vector<tal::TelemetryData>& telemetryData) noexcept
{
    // While not streaming every record is still seen (a sensor and its
    // device register at the first sight of their record, and every record
    // is counted), but no value is queued, so there is no batch to end, no
    // worker to wake and nothing to time.
    const bool streaming = streaming_.load(std::memory_order_acquire);
    const auto t0 = streaming ? std::chrono::steady_clock::now()
                              : std::chrono::steady_clock::time_point{};
    const uint64_t cpu0 = streaming ? threadCpuUs() : 0;
    for (const auto& d : telemetryData)
    {
        updateRecord(d); // noexcept: contains its own failures
    }
    if (!streaming)
    {
        batchHeld_.store(false, std::memory_order_release);
        return;
    }
    contained(mutex_, counters_, [&] {
        // The worker is woken for a batch that queued a value or left one
        // with a registration that is waiting for its reading, or when the
        // library still holds values no Dispatch has sent. A daemon polls
        // many devices that are not streamed; their batches end here.
        bool work = batchHeld_.exchange(false, std::memory_order_acq_rel);
        work = work || pendingHint_.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> qlock(queueMutex_);
            work = work || !queue_.empty();
            if (work)
            {
                batchEnd_ = true;
            }
        }
        if (work && worker_)
        {
            worker_->wake();
        }
        // The producer-path cost of this batch: the only thing the module
        // can cost the daemon's loop. One wall clock pair and one thread
        // CPU clock pair per batch, counters under mutex_; the worker logs
        // both histograms once a minute. Wall above CPU is preemption.
        const uint64_t cpuUs = threadCpuUs() - cpu0;
        const auto us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t0)
                .count());
        std::lock_guard<std::mutex> lock(mutex_);
        ++counters_.batches;
        ++counters_.batchTimeBuckets[batchBucket(us)];
        counters_.batchTimeMaxUs = std::max(counters_.batchTimeMaxUs, us);
        ++counters_.batchCpuBuckets[batchBucket(cpuUs)];
        counters_.batchCpuMaxUs = std::max(counters_.batchCpuMaxUs, cpuUs);
    });
}

uint64_t NstModule::threadCpuUs() noexcept
{
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
    {
        return 0; // no per-thread CPU clock: the CPU histogram reads zero
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000000u +
           static_cast<uint64_t>(ts.tv_nsec) / 1000u;
}

size_t NstModule::batchBucket(uint64_t us) noexcept
{
    return us <= 100      ? 0
           : us <= 1000   ? 1
           : us <= 10000  ? 2
           : us <= 100000 ? 3
                          : 4;
}

void NstModule::reportBatchTimes() noexcept
{
    // Worker thread, from workerDrain: one line a minute, so a bench run can
    // read the producer-path cost from the journal (p99 and max bounds).
    const uint64_t now = nowMs();
    if (lastBatchReportMs_ != 0 && now - lastBatchReportMs_ < 60000)
    {
        return;
    }
    lastBatchReportMs_ = now;
    Counters c;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        c = counters_;
    }
    if (c.batches == 0)
    {
        return;
    }
    logLine(LogLevel::Info,
            "producer batches " + std::to_string(c.batches) + ": <=100us " +
                std::to_string(c.batchTimeBuckets[0]) + ", <=1ms " +
                std::to_string(c.batchTimeBuckets[1]) + ", <=10ms " +
                std::to_string(c.batchTimeBuckets[2]) + ", <=100ms " +
                std::to_string(c.batchTimeBuckets[3]) + ", >100ms " +
                std::to_string(c.batchTimeBuckets[4]) + ", max " +
                std::to_string(c.batchTimeMaxUs) + " us; cpu <=100us " +
                std::to_string(c.batchCpuBuckets[0]) + ", <=1ms " +
                std::to_string(c.batchCpuBuckets[1]) + ", <=10ms " +
                std::to_string(c.batchCpuBuckets[2]) + ", <=100ms " +
                std::to_string(c.batchCpuBuckets[3]) + ", >100ms " +
                std::to_string(c.batchCpuBuckets[4]) + ", max " +
                std::to_string(c.batchCpuMaxUs) + " us");
}

// ------------------------------------------- contract v3: facts on the record

std::optional<double> NstModule::valueOf(const TelemetryData& d)
{
    if (d.rc != 0)
    {
        return std::nullopt; // error reading: not forwarded
    }
    const auto v = toDouble(d.value);
    if (!v || std::isnan(*v))
    {
        return std::nullopt;
    }
    return v;
}

SensorMeta NstModule::metaFrom(const TelemetryData& d)
{
    // The record carries the two static facts; slot 0 (the device's own
    // sensor): the catalog row is the truth for everything else.
    SensorMeta meta;
    meta.identity = Identity{Identity::Tier::DeviceUuid,
                             std::string(d.identity)};
    meta.definition = *d.definition;
    meta.periodMs = d.periodMs;
    return meta;
}

bool NstModule::sameIdentity(const Registration& reg, std::string_view identity)
{
    // Content compare, never the data pointer (contract v3: nsmd
    // reassigns its uuid string in place, so an unchanged pointer does not
    // mean unchanged content). 36 bytes next to the three-string map lookup.
    const std::string& bound = reg.meta.identity.value;
    return bound.size() == identity.size() &&
           (identity.empty() ||
            std::memcmp(bound.data(), identity.data(), identity.size()) == 0);
}

void NstModule::checkRevisionLocked(const tal::nst::Definition& def,
                                    DeferredLogs& logs)
{
    if (revisionChecked_ || def.revision == nullptr)
    {
        return; // a hand-written tal::nst::Definition carries none: nothing to
                // check
    }
    revisionChecked_ = true;
    if (installedRevision_ != def.revision)
    {
        // The producer's compiled-in revision against the installed
        // database's revision (sidecar file read at load): a daemon
        // hot-swapped from another image. Counted and logged once; the
        // offset/name guard in mapTelemetryLocked stays the hard stop.
        ++counters_.revisionMismatch;
        logs.push_back(
            {false, processName_ + " was built against catalogue " +
                        def.revision + " but this image carries " +
                        installedRevision_ +
                        "; ids come from the loaded database (logged once)"});
    }
}

bool NstModule::registerRecordLocked(const Key& key, const TelemetryData& d,
                                     DeferredLogs& logs)
{
    if (!mapTelemetryLocked(key, metaFrom(d), logs))
    {
        // Counted and logged by mapTelemetryLocked, once: later records of
        // this key with this identity are dropped without a lookup or log.
        refusedKeys_[key] = std::string(d.identity);
        return false;
    }
    const auto& reg = registry_.at(key);
    ++counters_.firstSightRegistered;
    bindKnobsOnAnchorLocked(std::get<0>(key), reg->meta.identity.value, logs);
    return true;
}

void NstModule::rebindLocked(Registry::iterator it, const TelemetryData& d,
                             DeferredLogs& logs)
{
    // The device behind this key changed (swap): register the key again
    // from the record. mapTelemetryLocked replaces the registration bound
    // to the old identity only after every check on the new one passed
    // (wire identity, caps, collision) and withdraws it in the same
    // critical section, so a refused rebind leaves the old registration
    // intact and the registry is never half-updated. The worker removes
    // the old sensor before it adds the new one (both posted under mutex_)
    // and removes the old device once its last sensor and knob are gone.
    const Key key = it->first;
    if (registerRecordLocked(key, d, logs))
    {
        ++counters_.rebinds;
    }
    // else: refusedKeys_[key] holds the new identity (registerRecordLocked);
    // records with it are counted updatesUnregistered without another
    // attempt, records with the bound identity keep streaming.
}

void NstModule::bindKnobsOnAnchorLocked(const std::string& anchorPath,
                                        const std::string& identity,
                                        DeferredLogs& logs)
{
    // Knobs held for this anchor (C.8): bind them with the identity.
    std::vector<HeldKnob> held;
    for (auto [b, e] = heldKnobs_.equal_range(anchorPath); b != e; ++b)
    {
        held.push_back(std::move(b->second));
    }
    heldKnobs_.erase(anchorPath);
    for (auto& h : held)
    {
        const tal::nst::KnobMeta meta{h.definition, identity, anchorPath};
        mapKnobLocked(h.key, meta, std::move(h.apply), std::move(h.post), logs);
    }
    // Bound knobs anchored here under another identity: rebind (the anchor's
    // device was swapped). mapKnobLocked posts the remove of the old
    // identity before the add of the new one; when it refuses the new one
    // it leaves the key unregistered (tables and wire agree). knobsRegistered
    // counts registrations made and is not decremented.
    std::vector<Key> rebind;
    for (const auto& [key, kr] : knobRegs_)
    {
        if (kr.anchorPath == anchorPath && kr.identity != identity)
        {
            rebind.push_back(key);
        }
    }
    for (const auto& key : rebind)
    {
        KnobReg kr = knobRegs_.at(key);
        const tal::nst::KnobMeta meta{kr.definition, identity, anchorPath};
        mapKnobLocked(key, meta, std::move(kr.apply), std::move(kr.post), logs);
    }
}

/** Producer thread, contract v3 C.1. mutex_ held throughout: registry
 *  lookups and inserts only; a post to the worker (a first sight, a changed
 *  period) is a queue push.
 *  Log lines of a refused first sight are composed under the lock and
 *  written after it (N2); anything thrown is counted, never propagated. */
void NstModule::updateRecord(const TelemetryData& d) noexcept
{
    DeferredLogs logs;
    contained(mutex_, counters_, [&] {
        std::shared_ptr<Registration> reg;
        std::lock_guard<std::mutex> lock(mutex_);
        // The probe is three views into the record (N1): the Key itself is
        // built only on the paths that store it (held or first sight).
        const KeyView probe{d.devicePath, d.interface, d.propName};
        auto it = registry_.find(probe);
        if (d.definition == nullptr)
        {
            // Not a NST value unless registered by hand: today's path.
            if (it == registry_.end())
            {
                ++counters_.updatesUnregistered;
                return;
            }
        }
        else if (d.identity.empty())
        {
            // The device is not discovered yet (edge case D.1): dropped
            // before any lookup, counted, never logged.
            ++counters_.updatesNoIdentity;
            return;
        }
        else if (it == registry_.end())
        {
            if (const auto refused = refusedKeys_.find(probe);
                refused != refusedKeys_.end() && refused->second == d.identity)
            {
                ++counters_.updatesUnregistered;
                return;
            }
            switch (catalogueState_)
            {
                case CatalogueState::Loading:
                {
                    // C.7: held with its value until the worker has read
                    // the catalog; the latest value wins.
                    const auto v = valueOf(d);
                    const auto value =
                        v ? std::optional{std::pair{*v, d.timestamp}}
                          : std::nullopt;
                    if (const auto held = pendingIndex_.find(probe);
                        held != pendingIndex_.end())
                    {
                        if (value)
                        {
                            pendingTelemetry_[held->second].value = value;
                        }
                        if (d.periodMs != 0)
                        {
                            // the latest stated period, as after the load
                            pendingTelemetry_[held->second].meta.periodMs =
                                d.periodMs;
                        }
                        ++counters_.updatesNotReady;
                        return;
                    }
                    const Key key{d.devicePath, d.interface, d.propName};
                    pendingIndex_[key] = pendingTelemetry_.size();
                    pendingTelemetry_.push_back(
                        PendingTelemetry{key, metaFrom(d), value, true});
                    ++counters_.acceptedBeforeCatalogue;
                    return;
                }
                case CatalogueState::Unloaded:
                case CatalogueState::Missing:
                    // No catalog: counted once per key, no log.
                    ++counters_.unmapped;
                    refusedKeys_[Key{d.devicePath, d.interface, d.propName}] =
                        std::string(d.identity);
                    return;
                case CatalogueState::Loaded:
                    break;
            }
            // First sight: the work registerTelemetry did, once per key.
            const Key key{d.devicePath, d.interface, d.propName};
            if (!registerRecordLocked(key, d, logs))
            {
                return;
            }
            it = registry_.find(probe);
        }
        else if (!sameIdentity(*it->second, d.identity))
        {
            // C.3. A rebind this identity was already refused for (the old
            // registration stayed intact) is not tried or logged again.
            if (const auto refused = refusedKeys_.find(probe);
                refused != refusedKeys_.end() && refused->second == d.identity)
            {
                ++counters_.updatesUnregistered;
                return;
            }
            rebindLocked(it, d, logs);
            it = registry_.find(probe);
            if (it == registry_.end() || !sameIdentity(*it->second, d.identity))
            {
                return; // refused under the new identity; counted there
            }
        }
        reg = it->second;
        if (d.definition != nullptr && d.periodMs != 0 &&
            reg->meta.periodMs != d.periodMs)
        {
            // The producer polls this sensor at another rate now (nsmd moves
            // a sensor to its priority loop when a later sensor shares its
            // command): the latest stated period is the one reported. A
            // record that states none (0) leaves the registered one. Two
            // integer compares per record; the read-out is rebuilt on the
            // worker, never here, and one queued rebuild covers every
            // change made before it runs.
            // The rebuild is queued before the period is taken: a post
            // that throws leaves the period and the flag as they were, so
            // the next record with this period tries again. The job runs
            // after this lock is released, so it sees the flag set.
            if (worker_ && !periodPublishQueued_)
            {
                worker_->post([this] {
                    {
                        std::lock_guard<std::mutex> queued(mutex_);
                        periodPublishQueued_ = false;
                    }
                    publishReadouts();
                });
                periodPublishQueued_ = true;
            }
            reg->meta.periodMs = d.periodMs;
        }
        const auto v = valueOf(d);
        if (!v)
        {
            ++counters_.nanSkipped;
            return;
        }
        // Lock-free readiness check (B11): the worker publishes the flag
        // with release after AcquireReading; reading itself is worker-owned.
        if (!reg->streamable.load(std::memory_order_acquire))
        {
            // C.5: one pending value per key, flushed by the worker once the
            // reading exists, so the first poll of a sensor streams.
            reg->pending = std::pair{*v, d.timestamp};
            ++counters_.updatesNotReady;
            batchHeld_.store(true, std::memory_order_release);
            return;
        }
        ++counters_.updates;
        if (!streaming_.load(std::memory_order_acquire))
        {
            return; // counted; the worker would only drop it
        }
        std::lock_guard<std::mutex> qlock(queueMutex_);
        if (queue_.size() >= kQueueCapacity)
        {
            queue_.pop_front();
            ++counters_.updatesDropped;
        }
        queue_.push_back(Item{reg, *v, d.timestamp});
    });
    emitLogs(logs); // after the lock: once per refused (key, identity)
    // No wake here: updateAggregateTelemetry wakes the worker once per batch.
}

size_t NstModule::heldKnobs() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return heldKnobs_.size();
}

void NstModule::applyConfig(bool enabled, const std::string& endpoint,
                            const std::string& actuationEndpoint)
{
    if (!worker_)
    {
        return;
    }
    worker_->post([this, enabled, endpoint, actuationEndpoint] {
        workerApplyConfig(enabled, endpoint, actuationEndpoint);
    });
}

std::optional<SensorMeta> NstModule::registration(const Key& key) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = registry_.find(key);
    if (it == registry_.end())
    {
        return std::nullopt;
    }
    return it->second->meta;
}

NstModule::Counters NstModule::counters() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return counters_;
}

namespace
{
#ifdef NST_ENABLE_STATISTICS
// api: nst_statistics.h StatisticsCounter (pin 5d3df0df); unused counters
// read zero. Order and names follow the enum.
constexpr std::array<std::pair<StatisticsCounter, const char*>, 22>
    kLibraryStatistics{{
        {NST_STATISTICS_PACKETS_SENT, "nst.lib.packets_sent"},
        {NST_STATISTICS_BYTES_SENT, "nst.lib.bytes_sent"},
        {NST_STATISTICS_SEND_FAILURES, "nst.lib.send_failures"},
        {NST_STATISTICS_PACKETS_RECEIVED, "nst.lib.packets_received"},
        {NST_STATISTICS_BYTES_RECEIVED, "nst.lib.bytes_received"},
        {NST_STATISTICS_PACKETS_FORWARDED, "nst.lib.packets_forwarded"},
        {NST_STATISTICS_ASYNC_SEND_FAILURES, "nst.lib.async_send_failures"},
        {NST_STATISTICS_CONNECTION_ATTEMPTS, "nst.lib.connection_attempts"},
        {NST_STATISTICS_CONNECTIONS_ESTABLISHED,
         "nst.lib.connections_established"},
        {NST_STATISTICS_CONNECTION_FAILURES, "nst.lib.connection_failures"},
        {NST_STATISTICS_CONNECTIONS_CLOSED, "nst.lib.connections_closed"},
        {NST_STATISTICS_TOTAL_PAYLOADS, "nst.lib.total_payloads"},
        {NST_STATISTICS_INVALID_PAYLOADS, "nst.lib.invalid_payloads"},
        {NST_STATISTICS_SENSOR_PAYLOADS, "nst.lib.sensor_payloads"},
        {NST_STATISTICS_TIMESERIES_PAYLOADS, "nst.lib.timeseries_payloads"},
        {NST_STATISTICS_AGGREGATE_PAYLOADS, "nst.lib.aggregate_payloads"},
        {NST_STATISTICS_WINDOW_READING, "nst.lib.window_reading"},
        {NST_STATISTICS_INSTANCE_READING, "nst.lib.instance_reading"},
        {NST_STATISTICS_SNAPSHOT, "nst.lib.snapshot"},
        {NST_STATISTICS_RAW_PAYLOADS, "nst.lib.raw_payloads"},
        {NST_STATISTICS_TOTAL_DATAGRAMS, "nst.lib.total_datagrams"},
        {NST_STATISTICS_INVALID_DATAGRAMS, "nst.lib.invalid_datagrams"},
    }};
static_assert(kLibraryStatistics.size() ==
              static_cast<size_t>(NST_STATISTICS_COUNT));
#endif

// nst_knobs::Status, spelled for `nst.knobs.status.<name>`.
constexpr std::array<const char*, static_cast<size_t>(nst_knobs::Status::Count)>
    kKnobStatusNames{"ok",          "invalid_value", "failed",
                     "unsupported", "invalid_knob",  "timeout"};
} // namespace

std::map<std::string, uint64_t> NstModule::statistics() const
{
    std::map<std::string, uint64_t> out;
    Counters c;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        c = counters_;
        out = libStats_; // nst.lib.* as last sampled by the worker
    }
    out["nst.registered"] = c.registered;
    out["nst.unmapped"] = c.unmapped;
    out["nst.deferred"] = c.deferred;
    out["nst.identity_refused"] = c.identityRefused;
    out["nst.revision_mismatch"] = c.revisionMismatch;
    out["nst.readout_updates"] = c.readoutUpdates;
    out["nst.readout_callbacks"] = c.readoutCallbacks;
    out["nst.readout_post_failed"] = c.readoutPostFailed;
    out["nst.updates"] = c.updates;
    out["nst.updates_unregistered"] = c.updatesUnregistered;
    out["nst.updates_not_ready"] = c.updatesNotReady;
    out["nst.updates_dropped"] = c.updatesDropped;
    out["nst.nan_skipped"] = c.nanSkipped;
    out["nst.values_added"] = c.valuesAdded;
    out["nst.values_saturated"] = c.valuesSaturated;
    out["nst.values_dropped"] = c.valuesDropped;
    out["nst.dispatches"] = c.dispatches;
    out["nst.recoveries"] = c.recoveries;
    out["nst.manifests"] = c.manifests;
    out["nst.unregistered"] = c.unregistered;
    out["nst.devices"] = c.devices;
    out["nst.library_registered"] = c.libraryRegistered;
    out["nst.failures"] = c.failures;
    out["nst.config_applied"] = c.configApplied;
    out["nst.knobs_registered"] = c.knobsRegistered;
    out["nst.knobs_refused"] = c.knobsRefused;
    out["nst.knobs_refused.no_apply"] = c.knobsRefusedNoApply;
    out["nst.knobs_refused.no_post"] = c.knobsRefusedNoPost;
    out["nst.knobs_refused.no_definition"] = c.knobsRefusedNoDefinition;
    out["nst.knobs_refused.no_catalogue"] = c.knobsRefusedNoCatalogue;
    out["nst.knobs_refused.schema_unknown"] = c.knobsRefusedSchemaUnknown;
    out["nst.knobs_refused.identity_collision"] =
        c.knobsRefusedIdentityCollision;
    out["nst.knobs_refused.invalid_identity"] = c.knobsRefusedInvalidIdentity;
    out["nst.knobs_refused.locator_taken"] = c.knobsRefusedLocatorTaken;
    out["nst.knobs_refused.busy"] = c.knobsRefusedBusy;
    out["nst.duplicate_identity"] = c.duplicateIdentity;
    out["nst.accepted_before_catalogue"] = c.acceptedBeforeCatalogue;
    out["nst.updates_no_identity"] = c.updatesNoIdentity;
    out["nst.first_sight_registered"] = c.firstSightRegistered;
    out["nst.rebinds"] = c.rebinds;
    out["nst.knobs_held"] = c.knobsHeld;
    out["nst.pending_flushed"] = c.pendingFlushed;
    out["nst.devices_removed"] = c.devicesRemoved;
    out["nst.detail_updates"] = c.detailUpdates;
    out["nst.devices_described"] = c.devicesDescribed;
    out["nst.caller_exceptions"] = c.callerExceptions;
    out["nst.registrations_refused_permanent"] =
        c.registrationsRefusedPermanent;
    out["nst.pending_dropped"] = c.pendingDropped;
    out["nst.batches"] = c.batches;
    out["nst.batch_time.le_100us"] = c.batchTimeBuckets[0];
    out["nst.batch_time.le_1ms"] = c.batchTimeBuckets[1];
    out["nst.batch_time.le_10ms"] = c.batchTimeBuckets[2];
    out["nst.batch_time.le_100ms"] = c.batchTimeBuckets[3];
    out["nst.batch_time.gt_100ms"] = c.batchTimeBuckets[4];
    out["nst.batch_time.max_us"] = c.batchTimeMaxUs;
    out["nst.batch_cpu.le_100us"] = c.batchCpuBuckets[0];
    out["nst.batch_cpu.le_1ms"] = c.batchCpuBuckets[1];
    out["nst.batch_cpu.le_10ms"] = c.batchCpuBuckets[2];
    out["nst.batch_cpu.le_100ms"] = c.batchCpuBuckets[3];
    out["nst.batch_cpu.gt_100ms"] = c.batchCpuBuckets[4];
    out["nst.batch_cpu.max_us"] = c.batchCpuMaxUs;
#ifdef NST_ENABLE_STATISTICS
    out["nst.statistics_available"] = 1;
#else
    out["nst.statistics_available"] = 0;
#endif
    if (const auto k = knobCounters())
    {
        out["nst.knobs.received"] = k->received;
        out["nst.knobs.applied"] = k->applied;
        out["nst.knobs.unknown_locator"] = k->unknownLocator;
        out["nst.knobs.refused_busy"] = k->refusedBusy;
        out["nst.knobs.refused_busy_registration"] = k->refusedBusyRegistration;
        out["nst.knobs.post_failed"] = k->postFailed;
        out["nst.knobs.timeouts"] = k->timeouts;
        out["nst.knobs.announce_failed"] = k->announceFailed;
        for (size_t i = 0; i < kKnobStatusNames.size(); ++i)
        {
            out[std::string("nst.knobs.status.") + kKnobStatusNames[i]] =
                k->perStatus[i];
        }
    }
    return out;
}

void NstModule::sampleLibraryStatistics() noexcept
{
#ifdef NST_ENABLE_STATISTICS
    if (!nst_)
    {
        return;
    }
    std::map<std::string, uint64_t> sample;
    try
    {
        for (const auto& [counter, name] : kLibraryStatistics)
        {
            sample[name] = nst_->GetStatisticsCounter(counter);
        }
    }
    catch (const std::exception& e)
    {
        failure(Fail::Config, std::string("statistics: ") + e.what());
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    libStats_.swap(sample);
#endif
}

size_t NstModule::size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return registry_.size();
}

NstModule::State NstModule::state() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

bool NstModule::streaming() const
{
    const State s = state();
    return s.libraryReady && s.enabled && s.active && !s.suspended;
}

NstModule::State NstModule::currentState() const noexcept
{
    State s;
    s.libraryReady = nst_ != nullptr;
    s.enabled = enabled_;
    s.active = active_;
    s.suspended = suspended_;
    s.sendFailing = sendFailing_;
    s.recoveryBackoff = recoveryBackoff_;
    return s;
}

void NstModule::syncStreaming() noexcept
{
    streaming_.store(enabled_ && active_ && !suspended_,
                     std::memory_order_release);
}

void NstModule::setPending(bool pending) noexcept
{
    pending_ = pending;
    pendingHint_.store(pending, std::memory_order_release);
}

void NstModule::publishState() noexcept
{
    syncStreaming();
    const State now = currentState();
    if (now != lastPublished_)
    {
        lastPublished_ = now;
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = now;
    }
    // The participant read-out depends on more than the flags (settings
    // read, settings problem, endpoint, device count): derived on every
    // publish, handed on only when it moved.
    publishParticipant();
}

void NstModule::setLibraryFactoryForTest(LibraryFactory factory)
{
    std::lock_guard<std::mutex> lock(mutex_);
    libraryFactory_ = std::move(factory);
}

void NstModule::setCatalogueLoaderForTest(CatalogueLoader loader)
{
    std::lock_guard<std::mutex> lock(mutex_);
    catalogueLoader_ = std::move(loader);
}

NstModule::CatalogueState NstModule::catalogueState() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return catalogueState_;
}

void NstModule::workerLoadCatalogue() noexcept
{
    CatalogueLoader loader;
    std::filesystem::path path;
    std::string processName;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        loader = catalogueLoader_;
        path = cataloguePath_;
        processName = processName_;
    }
    std::shared_ptr<const ::nst::SchemaDatabase> db;
    std::string error;
    try
    {
        // api: ::nst::SchemaDatabase::Load(path) reads the flatc-compiled
        // catalog (lib/gen/nst); throws on a missing or invalid file.
        db = loader ? loader(path) : ::nst::SchemaDatabase::Load(path.string());
        if (!db)
        {
            error = "schema database loader returned null";
        }
    }
    catch (const std::exception& e)
    {
        error = e.what();
    }
    if (db && nst_)
    {
        try
        {
            // Worker thread, before any AddDevice: the library resolves
            // Device::FindSensor and GetSensorManifestJson from it.
            nst_->SetSchemaDatabase(db);
        }
        catch (const std::exception& e)
        {
            error = std::string("SetSchemaDatabase: ") + e.what();
            db.reset();
        }
    }
    // The installed database's revision: a one-line sidecar the catalog
    // build installs beside the .bin (libnst exposes no Revision()). A
    // mismatch with the revision this module was generated from means the
    // daemon and the database come from different builds (hot-swap or
    // packaging): logged once, counted, and used by the per-producer check.
    std::string installedRevision;
    if (db)
    {
        // nvidia-5703.schemadb.bin -> nvidia-5703.schemadb.revision (the
        // catalog build installs both)
        std::ifstream rev(
            std::filesystem::path(path).replace_extension(".revision"));
        std::getline(rev, installedRevision);
        if (installedRevision.empty())
        {
            installedRevision = tal::nst_catalogue::revision();
            logLine(LogLevel::Warning,
                    "no revision file beside " + path.string() +
                        "; assuming this module's catalogue " +
                        installedRevision);
        }
        else if (installedRevision != tal::nst_catalogue::revision())
        {
            logLine(
                LogLevel::Warning,
                processName + " was built against catalogue " +
                    tal::nst_catalogue::revision() +
                    " but the installed schema database is " +
                    installedRevision +
                    "; mismatched daemon and database (hot-swap or packaging)");
        }
    }
    // Warm OpenSSL on this thread (S1): the first EVP_Digest of a process
    // initializes libcrypto (provider load, openssl.cnf read: file I/O).
    // The identity hash of a first sight runs on the producer thread under
    // mutex_, so that one-time cost must have been paid here, before any
    // registration is mapped. The value is discarded.
    try
    {
        [[maybe_unused]] const uint64_t warm =
            nst_identity::deviceIdFromUuid("warm-up");
    }
    catch (const std::exception& e)
    {
        logLine(LogLevel::Warning,
                std::string("identity digest warm-up failed: ") + e.what());
    }
    std::vector<PendingTelemetry> telemetry;
    std::vector<PendingKnob> knobs;
    DeferredLogs logs;
    bool loaded = false;
    size_t held = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        telemetry.swap(pendingTelemetry_);
        pendingIndex_.clear();
        knobs.swap(pendingKnobs_);
        held = telemetry.size() + knobs.size();
        if (db)
        {
            catalogue_ = std::move(db);
            installedRevision_ = installedRevision;
            if (installedRevision_ != tal::nst_catalogue::revision())
            {
                ++counters_.revisionMismatch;
            }
            catalogueState_ = CatalogueState::Loaded;
            loaded = true;
        }
        else
        {
            catalogue_.reset();
            catalogueState_ = CatalogueState::Missing;
        }
        // In registration order, as the producer made them; a failed map is
        // counted and logged exactly as a synchronous one would have been
        // (the log lines go out after the lock, below).
        for (auto& p : telemetry)
        {
            if (!catalogue_)
            {
                ++counters_.unmapped;
                continue;
            }
            if (!mapTelemetryLocked(p.key, p.meta, logs))
            {
                if (p.firstSight)
                {
                    refusedKeys_[p.key] = p.meta.identity.value;
                }
                continue;
            }
            auto& reg = registry_.at(p.key);
            reg->pending = p.value; // C.7: the value the record carried
            if (p.firstSight)
            {
                ++counters_.firstSightRegistered;
            }
            bindKnobsOnAnchorLocked(std::get<0>(p.key),
                                    reg->meta.identity.value, logs);
        }
        for (auto& k : knobs)
        {
            if (catalogue_)
            {
                const tal::nst::KnobMeta meta{k.definition, k.identity,
                                              k.anchorPath};
                mapKnobLocked(k.key, meta, std::move(k.apply),
                              std::move(k.post), logs);
            }
            else
            {
                refuseKnobLocked(k.key, KnobRefusal::NoCatalogue, logs);
            }
        }
        if (catalogue_)
        {
            // the lock is held here; the rebuild takes its own locks, so
            // post it
            worker_->post([this] { publishReadouts(); });
        }
    }
    if (loaded)
    {
        logLine(LogLevel::Info,
                "schema database " + path.string() + " loaded for " +
                    processName + " (catalogue " +
                    tal::nst_catalogue::revision() + ", " +
                    std::to_string(tal::nst_catalogue::schemaCount()) +
                    " schemas in this build); " + std::to_string(held) +
                    " registrations held during the read");
    }
    else
    {
        logLine(LogLevel::Error, "schema database " + path.string() +
                                     " not loaded: " + error +
                                     "; module inactive");
    }
    emitLogs(logs);
}

void NstModule::runRecoveryNowForTest()
{
    if (worker_)
    {
        worker_->post([this] {
            worker_->cancelRecovery();
            workerRecover();
        });
    }
}

void NstModule::runManifestRoundTimerNowForTest()
{
    if (worker_)
    {
        worker_->post([this] {
            // Armed on the loop, or recorded only (test clock).
            const bool armed = worker_->cancelManifestRound();
            const bool recorded = manifestWaitMs_.exchange(-1) >= 0;
            if (armed || recorded)
            {
                workerManifestRoundTimer();
            }
        });
    }
}

void NstModule::setManifestClockForTest(ManifestClock clock)
{
    manifestClock_ = std::move(clock);
}

std::optional<std::chrono::milliseconds> NstModule::manifestWaitForTest() const
{
    const auto ms = manifestWaitMs_.load();
    if (ms < 0)
    {
        return std::nullopt;
    }
    return std::chrono::milliseconds{ms};
}

void NstModule::runManifestDebounceNowForTest()
{
    if (worker_)
    {
        worker_->post([this] {
            if (worker_->cancelManifest())
            {
                workerManifestChanged();
            }
        });
    }
}

void NstModule::postForTest(std::function<void()> job)
{
    if (worker_)
    {
        worker_->post(std::move(job));
    }
}

// ------------------------------------------------------------ worker side

static bool sameDetail(const ::nst::DeviceDetail& a,
                       const ::nst::DeviceDetail& b)
{
    return a.type == b.type && a.id == b.id &&
           a.manufacturer == b.manufacturer && a.model_name == b.model_name &&
           a.model_version == b.model_version &&
           a.serial_number == b.serial_number && a.hw_revision == b.hw_revision;
}

/** Every non-empty field of `from` replaces the one in `detail`. */
static void overlayDetail(::nst::DeviceDetail& detail,
                          const ::nst::DeviceDetail& from)
{
    const auto lay = [](std::string& to, const std::string& value) {
        if (!value.empty())
        {
            to = value;
        }
    };
    lay(detail.type, from.type);
    lay(detail.id, from.id);
    lay(detail.manufacturer, from.manufacturer);
    lay(detail.model_name, from.model_name);
    lay(detail.model_version, from.model_version);
    lay(detail.serial_number, from.serial_number);
    lay(detail.hw_revision, from.hw_revision);
}

NstModule::DeviceEntry*
    NstModule::deviceFor(const std::string& identity, uint64_t deviceId,
                         const tal::nst::SchemaInfo& schema) noexcept
{
    if (auto it = devices_.find(identity); it != devices_.end())
    {
        if (it->second.schemaId != schema.schemaId)
        {
            failure(Fail::Registration,
                    "device " + identity + " already registered with schema " +
                        std::to_string(it->second.schemaId));
            return nullptr;
        }
        return &it->second;
    }
    DeviceEntry entry;
    entry.deviceId = deviceId;
    entry.schemaId = schema.schemaId;
    // Type, the schema name as model fallback and the identity as id;
    // manufacturer, model_version and hw_revision are not sent (binding
    // design section 10). What the producer described before this bind, or
    // what the device had before a rebuild (pldmd, D.3), is laid over it.
    entry.detail = nst_detail::initialDetail(schema, identity);
    if (const auto cached = detailCache_.find(identity);
        cached != detailCache_.end())
    {
        overlayDetail(entry.detail, cached->second.detail);
    }
    if (!nst_detail::sendsSerial(schema))
    {
        entry.detail.serial_number.clear(); // per-schema rule, section 10
    }
    try
    {
        // api: AddDevice(uint32_t iana_id, uint32_t schema_id <= 28 bits,
        // uint64_t device_id <= 62 bits); schemaId is parse-checked,
        // deviceId is masked by nst_identity::deviceIdFromUuid.
        entry.device = nst_->AddDevice(nst_identity::ianaNvidia,
                                       schema.schemaId, deviceId);
    }
    catch (const std::exception& e)
    {
        failure(Fail::Registration, std::string("AddDevice: ") + e.what());
        return nullptr;
    }
    if (entry.device == nullptr)
    {
        failure(Fail::Registration, "AddDevice returned null");
        return nullptr;
    }
    logLine(LogLevel::Info, "device " + identity + " registered as " +
                                (schema.name != nullptr ? schema.name : "") +
                                " (schema " + hex32(schema.schemaId) +
                                ", device " +
                                nst_identity::deviceIdHex(deviceId) + ")");
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++counters_.devices;
    }
    publishDetail(identity, entry.detail);
    auto [it, inserted] = devices_.emplace(identity, std::move(entry));
    return &it->second;
}

void NstModule::workerRegister(
    const std::shared_ptr<Registration>& reg) noexcept
{
    if (!nst_ || !reg || !reg->alive)
    {
        return;
    }
    auto* entry = deviceFor(reg->meta.identity.value, reg->deviceId,
                            *reg->schema);
    if (entry == nullptr)
    {
        // Device bound to another schema, or AddDevice refused/threw: the
        // library will not take this registration; never retried.
        markRefused(*reg);
        return;
    }
    try
    {
        ::nst::SensorInfo info;
        const int32_t sensorId = wireSensorId(reg->sensorId);
        info.sensor_id = sensorId;
        info.unit = reg->unit;
        info.device_detail = entry->detail;
        entry->device->AddSensor(std::move(info));
        if (reg->device == nullptr)
        {
            ++entry->boundSensors; // first time in this device's manifest
        }
        // In the library's manifest from here on, whatever becomes of the
        // reading: a manifest round announces it. New in the manifest is a
        // change of its own, armed here so that the sensor is announced
        // after the debounce also when the reading below is not handed
        // back or the library throws; a re-add (lost-reading retry, detail)
        // keeps the id and arms nothing here.
        if (const auto at = std::lower_bound(entry->manifestSensors.begin(),
                                             entry->manifestSensors.end(),
                                             sensorId);
            at == entry->manifestSensors.end() || *at != sensorId)
        {
            entry->manifestSensors.insert(at, sensorId);
            worker_->armManifest(kManifestDebounce);
        }
        reg->device = entry->device;
        // interval_ms 0 (api: uint64_t): the library stamps each value with
        // its own clock; the producer's timestamp never reaches the wire.
        reg->reading = entry->device->AcquireReading(sensorId, reg->precision,
                                                     0);
        if (reg->reading == nullptr)
        {
            // Transient (the library ran out of readings): retried on the
            // recovery timer at the doubling backoff.
            reg->streamable.store(false, std::memory_order_release);
            failure(Fail::Registration, "AcquireReading returned null");
            armLostRetry();
            return;
        }
        reg->streamable.store(true, std::memory_order_release);
    }
    catch (const std::exception& e)
    {
        reg->streamable.store(false, std::memory_order_release);
        reg->reading = nullptr;
        failure(Fail::Registration, std::string("AddSensor: ") + e.what());
        markRefused(*reg); // permanent: the library rejected the sensor
        return;
    }
    std::optional<std::pair<double, uint64_t>> pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++counters_.libraryRegistered;
        pending = std::exchange(reg->pending, std::nullopt);
    }
    logLine(LogLevel::Debug, std::string("sensor ") +
                                 (reg->meta.definition.name != nullptr
                                      ? reg->meta.definition.name
                                      : "") +
                                 " registered (schema " +
                                 hex32(reg->schema->schemaId) + ", sensor " +
                                 std::to_string(reg->sensorId) + ")");
    worker_->armManifest(kManifestDebounce);
    // C.5: the value that arrived before the reading existed streams now,
    // under the same gate as workerDrain; while not streaming it is stale
    // by the time streaming starts and is dropped (counted pendingDropped;
    // its arrival was counted updatesNotReady).
    const bool streamNow = enabled_ && active_ && !suspended_ &&
                           !(sendFailing_ && pending_);
    if (pending && !streamNow)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++counters_.pendingDropped;
    }
    if (pending && streamNow)
    {
        try
        {
            bool clamped = false;
            reg->reading->AddValue(
                valueFor(reg->precision, pending->first * reg->scale, clamped));
            setPending(true);
            ++addedSinceSuccess_;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ++counters_.pendingFlushed;
                ++counters_.valuesAdded;
                counters_.valuesSaturated += clamped ? 1 : 0;
            }
            worker_->armDispatch(kDispatchFallback);
        }
        catch (const std::exception& e)
        {
            failure(Fail::AddValue, e.what());
            resetReadings();
        }
    }
}

void NstModule::workerUnregister(
    const std::shared_ptr<Registration>& reg) noexcept
{
    if (!nst_ || !reg || reg->device == nullptr)
    {
        return;
    }
    reg->streamable.store(false, std::memory_order_release);
    const bool hadReading = reg->reading != nullptr;
    try
    {
        const int32_t sensorId = wireSensorId(reg->sensorId);
        // No longer announced, whatever the library answers below: it
        // refuses a manifest part that names a sensor it does not have.
        if (auto it = devices_.find(reg->meta.identity.value);
            it != devices_.end())
        {
            std::erase(it->second.manifestSensors, sensorId);
        }
        if (hadReading)
        {
            reg->device->ReleaseReading(reg->reading);
        }
        reg->device->RemoveSensor(sensorId);
    }
    catch (const std::exception& e)
    {
        failure(Fail::Registration, std::string("remove: ") + e.what());
    }
    reg->reading = nullptr;
    reg->device = nullptr;
    if (hadReading)
    {
        // Only a live reading was counted (a lost one left the count at
        // the reset that lost it).
        std::lock_guard<std::mutex> lock(mutex_);
        if (counters_.libraryRegistered > 0)
        {
            --counters_.libraryRegistered;
        }
    }
    if (auto it = devices_.find(reg->meta.identity.value);
        it != devices_.end() && it->second.boundSensors > 0)
    {
        --it->second.boundSensors;
    }
    worker_->armManifest(kManifestDebounce);
    workerRemoveDevice(reg->meta.identity.value);
}

void NstModule::workerRemoveDevice(const std::string& identity) noexcept
{
    const auto it = devices_.find(identity);
    if (it == devices_.end() || it->second.boundSensors != 0 ||
        !it->second.knobKeys.empty())
    {
        return; // still announcing something under this URN
    }
    try
    {
        // api: ::nst::Nst::RemoveDevice invalidates the Device and every
        // handle acquired from it; none is live here (boundSensors 0, the
        // knobs were announced away by KnobRegistry::unregisterKnob).
        if (nst_ && it->second.device != nullptr)
        {
            nst_->RemoveDevice(it->second.device);
        }
    }
    catch (const std::exception& e)
    {
        failure(Fail::Registration, std::string("RemoveDevice: ") + e.what());
    }
    logLine(LogLevel::Info, "device " + identity + " removed (schema " +
                                hex32(it->second.schemaId) +
                                "): last sensor and knob gone");
    devices_.erase(it);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++counters_.devicesRemoved;
        detailViews_.erase(identity); // detailCache_ keeps the detail
    }
    worker_->armManifest(kManifestDebounce);
}

// ---------------------------------------------------- device detail

void NstModule::workerDescribeDevice(const std::string& identity,
                                     const DescribedDetail& described) noexcept
{
    ::nst::DeviceDetail given;
    given.id = described.id;
    given.model_name = described.modelName;
    given.serial_number = described.serialNumber;
    // The cache first: a device not bound yet takes it at deviceFor; a
    // device removed and added again (rebuild) keeps it.
    auto& cached = detailCache_[identity];
    overlayDetail(cached.detail, given);
    const auto it = devices_.find(identity);
    if (it == devices_.end())
    {
        return; // used at the first bind
    }
    auto& entry = it->second;
    ::nst::DeviceDetail detail = entry.detail;
    overlayDetail(detail, given);
    if (const tal::nst::SchemaInfo* schema =
            tal::nst_catalogue::schemaInfo(entry.schemaId);
        schema == nullptr || !nst_detail::sendsSerial(*schema))
    {
        detail.serial_number.clear(); // per-schema rule, section 10
    }
    if (sameDetail(detail, entry.detail))
    {
        return; // same values again: nothing to re-announce
    }
    entry.detail = detail;
    cached.detail = entry.detail;
    logLine(LogLevel::Info, "device " + identity +
                                " described by the producer: id " +
                                entry.detail.id + ", model " +
                                entry.detail.model_name + ", serial " +
                                (entry.detail.serial_number.empty()
                                     ? std::string{"-"}
                                     : entry.detail.serial_number));
    workerApplyDetail(identity, entry);
}

void NstModule::publishDetail(const std::string& identity,
                              const ::nst::DeviceDetail& detail) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    detailViews_[identity] = DetailView{detail.id, detail.serial_number};
}

void NstModule::workerApplyDetail(const std::string& identity,
                                  DeviceEntry& entry) noexcept
{
    // api: Device::AddSensor of an existing sensor id replaces its manifest
    // entry (nst_api.h); readings are untouched. libnst has no per-device
    // detail setter, so every bound sensor of the device is re-added.
    std::vector<std::shared_ptr<Registration>> regs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [key, reg] : registry_)
        {
            if (reg->device != nullptr && reg->meta.identity.value == identity)
            {
                regs.push_back(reg);
            }
        }
    }
    for (const auto& reg : regs)
    {
        try
        {
            ::nst::SensorInfo info;
            info.sensor_id = wireSensorId(reg->sensorId);
            info.unit = reg->unit;
            info.device_detail = entry.detail;
            reg->device->AddSensor(std::move(info));
        }
        catch (const std::exception& e)
        {
            failure(Fail::Registration,
                    std::string("AddSensor (detail): ") + e.what());
        }
    }
    publishDetail(identity, entry.detail);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++counters_.detailUpdates;
    }
    worker_->armManifest(kManifestDebounce);
    publishReadouts();
}

void NstModule::workerDrain() noexcept
{
    reportBatchTimes();
    std::deque<Item> items;
    bool batchEnd = false;
    {
        std::lock_guard<std::mutex> qlock(queueMutex_);
        items.swap(queue_);
        batchEnd = batchEnd_;
        batchEnd_ = false;
    }
    if (!nst_ || items.empty())
    {
        if (batchEnd && pending_)
        {
            workerDispatch();
        }
        return;
    }
    // While sends fail, only one probe batch is open at a time: this drain
    // adds values only if nothing is waiting for a Dispatch.
    const bool stream = enabled_ && active_ && !suspended_ &&
                        !(sendFailing_ && pending_);
    uint64_t added = 0;
    uint64_t saturated = 0;
    for (auto& item : items)
    {
        auto& reg = *item.reg;
        if (!stream || suspended_ || !reg.alive || reg.reading == nullptr)
        {
            continue;
        }
        try
        {
            bool clamped = false;
            reg.reading->AddValue(
                valueFor(reg.precision, item.value * reg.scale, clamped));
            saturated += clamped ? 1 : 0;
            setPending(true);
            ++added;
            ++addedSinceSuccess_;
        }
        catch (const std::exception& e)
        {
            failure(Fail::AddValue, e.what());
            resetReadings(); // the next value starts clean
        }
    }
    if (added != 0)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        counters_.valuesAdded += added;
        counters_.valuesSaturated += saturated;
    }
    if (!pending_)
    {
        return;
    }
    if (batchEnd)
    {
        workerDispatch();
    }
    else
    {
        worker_->armDispatch(kDispatchFallback);
    }
}

void NstModule::workerDispatch() noexcept
{
    if (!nst_ || !enabled_ || !active_ || suspended_)
    {
        setPending(false);
        return;
    }
    if (!pending_)
    {
        return;
    }
    setPending(false);
    bool sent = false;
    try
    {
        sent = nst_->Dispatch();
        if (!sent)
        {
            failure(Fail::DispatchRejected, "send failed, batch discarded");
        }
    }
    catch (const std::exception& e)
    {
        failure(Fail::DispatchThrew, e.what());
    }
    sampleLibraryStatistics();
    if (sent)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++counters_.dispatches;
        }
        success();
        return;
    }
    // The library keeps a failed batch; drop it so it never grows past one
    // batch, and let workerDrain open one probe batch at a time.
    sendFailing_ = true;
    resetReadings();
    publishState();
}

/** Worker thread: release and re-acquire every live reading so the library
 *  holds no value; what was added since the last successful Dispatch counts
 *  as dropped. A reading that cannot be re-acquired is left null and leaves
 *  the libraryRegistered count; the recovery timer is armed so that
 *  registerLost() tries again even while streaming is not suspended (the
 *  sensor would otherwise stay silent: its updates return as not ready and
 *  never produce the failures that arm a recovery). */
void NstModule::resetReadings() noexcept
{
    std::vector<std::shared_ptr<Registration>> regs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [key, reg] : registry_)
        {
            if (reg->reading != nullptr && reg->device != nullptr)
            {
                regs.push_back(reg);
            }
        }
    }
    size_t lost = 0;
    for (auto& reg : regs)
    {
        reg->streamable.store(false, std::memory_order_release);
        try
        {
            reg->device->ReleaseReading(reg->reading);
            reg->reading = reg->device->AcquireReading(
                wireSensorId(reg->sensorId), reg->precision, 0);
            if (reg->reading != nullptr)
            {
                reg->streamable.store(true, std::memory_order_release);
            }
        }
        catch (...)
        {
            reg->reading = nullptr;
        }
        if (reg->reading == nullptr)
        {
            ++lost;
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        counters_.valuesDropped += addedSinceSuccess_;
        counters_.libraryRegistered -=
            std::min<uint64_t>(counters_.libraryRegistered, lost);
        // S3: a value the producer stored while `streamable` was false
        // during this reset (between the release and the re-acquire) is
        // discarded for every re-acquired reading: nobody would flush it
        // until a later lost-reading retry, by which time it is stale. Its
        // arrival was counted updatesNotReady; the next poll supplies a
        // fresh value. A reading still lost keeps its pending value: the
        // producer refreshes it on every poll until the re-acquire flushes
        // it.
        for (auto& reg : regs)
        {
            if (reg->reading != nullptr)
            {
                reg->pending.reset();
            }
        }
    }
    addedSinceSuccess_ = 0;
    setPending(false);
    if (lost != 0)
    {
        failure(Fail::Registration,
                std::to_string(lost) + " reading(s) not re-acquired");
        armLostRetry();
    }
}

void NstModule::armLostRetry() noexcept
{
    if (suspended_)
    {
        // The recovery already armed at its backoff covers this (rearm
        // registers the lost ones); do not shorten it.
        return;
    }
    worker_->armRecovery(recoveryBackoff_);
    recoveryBackoff_ = std::min(recoveryBackoff_ * 2, kRecoveryMax);
    publishState();
}

void NstModule::markRefused(Registration& reg) noexcept
{
    if (reg.refused.exchange(true))
    {
        return; // counted at the first refusal
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.registrationsRefusedPermanent;
}

size_t NstModule::registerLost() noexcept
{
    std::vector<std::shared_ptr<Registration>> regs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [key, reg] : registry_)
        {
            // Refused for good (Registration::refused): never retried; a
            // rebind or re-registration makes a new Registration.
            if (reg->reading == nullptr && !reg->refused)
            {
                regs.push_back(reg);
            }
        }
    }
    size_t lost = 0;
    for (auto& reg : regs)
    {
        workerRegister(reg); // arms the retry itself when the reading is lost
        if (reg->alive && reg->reading == nullptr && !reg->refused)
        {
            ++lost;
        }
    }
    return lost;
}

/** Worker thread, recovery timer. Suspended: leave the suspension if the
 *  module is still meant to stream, start from clean readings and announce
 *  the manifest again (the next failure cycle re-arms with a doubled delay).
 *  Not suspended: the timer was armed by resetReadings() for readings the
 *  library did not hand back; register them again and keep retrying while
 *  any stays lost. */
void NstModule::workerRecover() noexcept
{
    if (!nst_ || !enabled_ || !active_)
    {
        return;
    }
    if (!suspended_)
    {
        // Lost readings only; workerRegister re-arms this timer at the
        // doubling backoff for each one still lost.
        registerLost();
        return;
    }
    rearm();
    resetReadings();
    workerManifestNow();
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.recoveries;
}

void NstModule::flushPending() noexcept
{
    if (!nst_ || !active_)
    {
        return;
    }
    // Non-fatal: a refused flush only counts when there was a batch to send;
    // with nothing pending the library legitimately has nothing to dispatch.
    const bool hadPending = pending_;
    setPending(false);
    bool sent = false;
    try
    {
        sent = nst_->Dispatch();
        if (!sent && hadPending)
        {
            failure(Fail::DispatchRejected,
                    "flush: send failed, batch discarded");
        }
    }
    catch (const std::exception& e)
    {
        failure(Fail::DispatchThrew, std::string("flush: ") + e.what());
    }
    if (!sent && hadPending)
    {
        // The library keeps a failed batch (same as workerDispatch): drop it
        // here too, or the values would go out after the endpoint or the
        // active state has changed.
        resetReadings();
    }
}

bool NstModule::isNumericUdpEndpoint(const std::string& endpoint)
{
    static constexpr std::string_view scheme = "udp://";
    if (endpoint.size() <= scheme.size() ||
        endpoint.compare(0, scheme.size(), scheme) != 0)
    {
        return false;
    }
    const auto rest = std::string_view(endpoint).substr(scheme.size());
    const auto colon = rest.rfind(':');
    if (colon == std::string_view::npos || colon == 0 ||
        colon + 1 >= rest.size())
    {
        return false;
    }
    const auto host = rest.substr(0, colon);
    const auto port = rest.substr(colon + 1);
    for (char c : host)
    {
        if (!(std::isdigit(static_cast<unsigned char>(c)) || c == '.'))
        {
            return false;
        }
    }
    unsigned long p = 0;
    for (char c : port)
    {
        if (!std::isdigit(static_cast<unsigned char>(c)))
        {
            return false;
        }
        p = p * 10 + static_cast<unsigned long>(c - '0');
    }
    return p >= 1 && p <= 65535;
}

void NstModule::workerApplyConfig(bool enabled, std::string endpoint,
                                  std::string actuationEndpoint) noexcept
{
    if (!nst_)
    {
        return;
    }
    const bool wasEnabled = enabled_;
    const bool wasActive = active_;
    enabled_ = enabled;
    // A configuration has reached the module, whether from the settings
    // object or from a daemon calling applyConfig itself: the participant
    // read-out no longer says "settings not read yet".
    settingsRead_ = true;
    if (!endpoint.empty() && !isNumericUdpEndpoint(endpoint))
    {
        failure(Fail::Config, "endpoint '" + endpoint +
                                  "' rejected: only numeric udp://host:port");
        endpoint.clear();
    }
    bool endpointChanged = false;
    bool configChanged = wasEnabled != enabled_;
    try
    {
        if (endpoint != endpoint_)
        {
            // Quiesce, re-point, re-apply transport parameters (libnst
            // resets the packet size on an endpoint change); flush first so
            // nothing stale is emitted later.
            flushPending();
            nst_->SetConfig(::nst::ConfigKey::ACTIVE, false);
            active_ = false;
            if (!endpoint.empty())
            {
                nst_->SetConfig(::nst::ConfigKey::ENDPOINT_URL, endpoint);
                // api: the numeric key takes ConfigValue uint64_t, which
                // kPacketSize is.
                nst_->SetConfig(::nst::ConfigKey::TRANSPORT_PACKET_SIZE,
                                kPacketSize);
                // No automatic send by the library: its manifest timer
                // sends the whole manifest in one go under its state lock.
                // The module sends it in parts (workerManifestStep) and
                // repeats the round itself every kManifestInterval.
                nst_->SetConfig(::nst::ConfigKey::MANIFEST_AUTO_SEND, false);
                nst_->SetConfig(::nst::ConfigKey::TELEMETRY_AUTO_SEND, false);
            }
            endpoint_ = endpoint;
            endpointChanged = true;
            configChanged = true;
        }
        const bool wantActive = enabled_ && !endpoint_.empty();
        if (active_ && !wantActive)
        {
            flushPending();
        }
        if (wantActive != active_ || endpointChanged)
        {
            nst_->SetConfig(::nst::ConfigKey::ACTIVE, wantActive);
            active_ = wantActive;
        }
        if (actuationEndpoint != actuationEndpoint_)
        {
            configChanged = true;
            if (!actuationEndpoint.empty() &&
                actuationEndpoint.rfind("tcp://", 0) != 0)
            {
                failure(Fail::Config, "actuation endpoint '" +
                                          actuationEndpoint +
                                          "' rejected: tcp:// only");
                actuationEndpoint.clear();
            }
            if (knobs_ && !knobs_->applyEndpoint(actuationEndpoint))
            {
                // Previous value kept so the next reconcile retries.
                failure(Fail::Config, "actuation endpoint '" +
                                          actuationEndpoint +
                                          "' not applied by the library");
            }
            else
            {
                if (!knobs_)
                {
                    nst_->SetConfig(::nst::ConfigKey::ACTUATION_ENDPOINT_URL,
                                    actuationEndpoint);
                }
                actuationEndpoint_ = actuationEndpoint;
            }
        }
    }
    catch (const std::exception& e)
    {
        active_ = false;
        applyRejected_ = true; // the read-out says InvalidConfiguration
        stopManifestRound();   // inactive: nothing to announce to
        manifestRepeatNext_ = kManifestActivationRepeats.size();
        failure(Fail::Config, e.what());
        publishState();
        return;
    }
    applyRejected_ = false;
    {
        // Counter and flags in one critical section: a reader that sees the
        // count sees the configuration it counts.
        std::lock_guard<std::mutex> lock(mutex_);
        ++counters_.configApplied;
        lastPublished_ = currentState();
        state_ = lastPublished_;
    }
    syncStreaming();
    if (!enabled_)
    {
        worker_->cancelRecovery();
    }
    else if (configChanged)
    {
        rearm(); // a new configuration always gets a fresh start
    }
    if (!active_)
    {
        // Switched off or no endpoint: the round in progress ends here,
        // its timer is disarmed and the repeats still pending after the
        // last activation are dropped; the next activation starts afresh.
        stopManifestRound();
        manifestRepeatNext_ = kManifestActivationRepeats.size();
    }
    else if (endpointChanged || (enabled_ && !wasEnabled) || !wasActive)
    {
        // A new listener, or the library active again (also after an
        // apply the library had rejected): every entry from the start.
        // Nothing else arms the periodic round.
        workerManifestNow();
    }
    logLine(LogLevel::Info,
            std::string("config applied: enabled ") +
                (enabled_ ? "true" : "false") + ", active " +
                (active_ ? "true" : "false") + ", endpoint " + endpoint_ +
                ", actuation " + (actuationEndpoint_.empty() ? "off" : "on") +
                ", suspended " + (suspended_ ? "true" : "false"));
}

void NstModule::rearm() noexcept
{
    if (suspended_)
    {
        logLine(LogLevel::Info, "re-armed after " +
                                    std::to_string(consecutiveFailures_) +
                                    " consecutive failures");
    }
    suspended_ = false;
    sendFailing_ = false;
    consecutiveFailures_ = 0;
    worker_->cancelRecovery();
    publishState();
    registerLost(); // a reading still lost re-arms the timer (armLostRetry)
}

std::chrono::steady_clock::time_point NstModule::manifestNow() const
{
    return manifestClock_ ? manifestClock_() : std::chrono::steady_clock::now();
}

bool NstModule::manifestEmpty() const noexcept
{
    return std::ranges::all_of(devices_, [](const auto& device) {
        return device.second.manifestSensors.empty();
    });
}

void NstModule::workerManifestNow() noexcept
{
    publishReadouts();
    // The listener may not be up yet and a refused datagram goes
    // unnoticed: the round is repeated at kManifestActivationRepeats from
    // now (armNextManifestRound, at the end of each round).
    manifestActivatedAt_ = manifestNow();
    manifestRepeatNext_ = 0;
    startManifestRound();
}

void NstModule::armManifestWait(std::chrono::milliseconds delay,
                                bool repeat) noexcept
{
    manifestRepeatArmed_ = repeat;
    manifestWaitMs_.store(delay.count());
    if (!manifestClock_)
    {
        worker_->armManifestRound(delay);
    }
}

void NstModule::armNextManifestRound(bool again) noexcept
{
    if (again)
    {
        worker_->armManifestRound(kManifestGap);
        return;
    }
    if (manifestRepeatNext_ < kManifestActivationRepeats.size())
    {
        // Counted from the activation; a repeat whose time has passed
        // (the round took longer) goes one tick from now, never at once
        // and never over a running round.
        const auto due = manifestActivatedAt_ +
                         kManifestActivationRepeats[manifestRepeatNext_];
        armManifestWait(
            std::max(kManifestGap, std::chrono::ceil<std::chrono::milliseconds>(
                                       due - manifestNow())),
            true);
        return;
    }
    armManifestWait(kManifestInterval, false);
}

void NstModule::workerManifestChanged() noexcept
{
    // The read-out follows every manifest change, streaming or not:
    // devices register before streaming is enabled.
    publishReadouts();
    if (manifestRoundRunning_)
    {
        // The round in progress reads the devices as they are at each
        // tick, so it stays valid, but it may already be past the device
        // that changed: one full round follows it.
        manifestRoundAgain_ = true;
        return;
    }
    startManifestRound();
}

void NstModule::workerManifestRoundTimer() noexcept
{
    if (manifestRoundRunning_)
    {
        workerManifestStep();
        return;
    }
    if (manifestRepeatArmed_)
    {
        // The repeat this timer waited for is taken by this round (the
        // timer may run a moment ahead of the clock, so by its turn, not
        // by comparing times).
        ++manifestRepeatNext_;
        if (manifestEmpty())
        {
            // Nothing to announce again: no round, on to the next wait.
            armNextManifestRound(false);
            return;
        }
    }
    startManifestRound();
}

void NstModule::stopManifestRound() noexcept
{
    manifestRound_.clear();
    manifestRoundNext_ = 0;
    manifestRoundAfter_.reset();
    manifestRoundRunning_ = false;
    manifestRoundFailed_ = false;
    manifestRoundAgain_ = false;
    manifestRepeatArmed_ = false;
    manifestWaitMs_.store(-1);
    worker_->cancelManifestRound();
}

void NstModule::startManifestRound() noexcept
{
    stopManifestRound();
    if (!nst_ || !active_)
    {
        return; // the library drops a manifest while inactive anyway
    }
    manifestRound_.reserve(devices_.size());
    for (const auto& [identity, entry] : devices_)
    {
        manifestRound_.push_back(identity);
    }
    manifestRoundRunning_ = true;
    manifestRoundStartedAt_ = manifestNow();
    workerManifestStep(); // the first part goes out now
}

void NstModule::workerManifestStep() noexcept
{
    // A round runs only while the library is active: it starts active
    // (startManifestRound) and workerApplyConfig, the one place that turns
    // the library inactive, stops it before returning.
    size_t budget = kManifestChunkSensors;
    while (budget > 0 && manifestRoundNext_ < manifestRound_.size())
    {
        // The device as it is now: removed since the round began, or with
        // nothing (more) to announce, it is passed over.
        const auto it = devices_.find(manifestRound_[manifestRoundNext_]);
        if (it == devices_.end())
        {
            ++manifestRoundNext_;
            manifestRoundAfter_.reset();
            continue;
        }
        const std::vector<int32_t>& ids = it->second.manifestSensors;
        const auto first = manifestRoundAfter_
                               ? std::upper_bound(ids.begin(), ids.end(),
                                                  *manifestRoundAfter_)
                               : ids.begin();
        const size_t left = static_cast<size_t>(ids.end() - first);
        const size_t count = std::min(budget, left);
        if (count == left)
        {
            ++manifestRoundNext_; // this part ends the device
            manifestRoundAfter_.reset();
        }
        else
        {
            manifestRoundAfter_ = first[count - 1];
        }
        if (count == 0)
        {
            continue;
        }
        budget -= count;
        try
        {
            // api: DispatchSensorManifest(const int32_t*, size_t): the
            // entries go out in packets of kPacketSize; it throws, and
            // sends nothing, when the device does not have one of the ids.
            it->second.device->DispatchSensorManifest(&*first, count);
        }
        catch (const std::exception& e)
        {
            // The cursor is already past this part: the round goes on, so
            // one refused part cannot keep the other devices unannounced.
            // Not a streaming failure: it never suspends (failure()).
            manifestRoundFailed_ = true;
            failure(Fail::Manifest, e.what());
        }
    }
    if (manifestRoundNext_ < manifestRound_.size())
    {
        worker_->armManifestRound(kManifestGap);
        return;
    }
    const bool failed = manifestRoundFailed_;
    const bool again = manifestRoundAgain_;
    stopManifestRound();
    if (!failed)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++counters_.manifests;
    }
    // A round that started at or after a pending repeat's time (the round
    // of a change, or one that began late) stands in for that repeat.
    while (manifestRepeatNext_ < kManifestActivationRepeats.size() &&
           manifestActivatedAt_ +
                   kManifestActivationRepeats[manifestRepeatNext_] <=
               manifestRoundStartedAt_)
    {
        ++manifestRepeatNext_;
    }
    // The next round: one tick from now when a change came during this
    // one, otherwise the next repeat after the activation or the periodic
    // round, also after a refused part.
    armNextManifestRound(again);
}

/** Worker thread: read the settings object. The read is asynchronous: this
 *  loop also carries dispatch, the manifest timer and the shutdown job, so a
 *  slow or absent settings service must not hold it for the D-Bus timeout.
 *  The outcome arrives on this same thread (workerSettingsReply); a new read
 *  cancels one still in flight. Any error keeps the current configuration,
 *  counts as Fail::Settings and re-arms the retry timer. */
void NstModule::workerSettingsRead() noexcept
{
    auto* settings = worker_ ? worker_->settings() : nullptr;
    if (settings == nullptr)
    {
        return;
    }
    try
    {
        settings->read(
            [this](nst_settings::Properties props, std::string error) {
            workerSettingsReply(props, error);
        });
    }
    catch (const std::exception& e)
    {
        failure(Fail::Settings, e.what());
        worker_->armSettingsRetry(kSettingsRetry);
    }
}

void NstModule::workerSettingsReply(const nst_settings::Properties& props,
                                    const std::string& error) noexcept
{
    if (!worker_ || worker_->stopping())
    {
        return; // teardown in progress: the library is being released
    }
    if (!error.empty())
    {
        failure(Fail::Settings, error);
        worker_->armSettingsRetry(kSettingsRetry);
        publishState(); // Stopped, SettingsNotRead until a read succeeds
        return;
    }
    settingsRead_ = true;
    // Typed properties of the telemetry and actuation objects (merged by
    // the source) composed into the two libnst URIs; a destination the producer
    // cannot use streams nothing and is counted.
    const auto endpoints = nst_settings::endpointsFrom(props);
    // N7: a problem is counted (and logged) when it appears or changes, not
    // on every re-read of the same unusable configuration (each
    // PropertiesChanged and each retry re-reads it).
    if (!endpoints.problem.empty() && endpoints.problem != lastSettingsProblem_)
    {
        failure(Fail::Config, endpoints.problem);
    }
    lastSettingsProblem_ = endpoints.problem;
    lastSettingsTransport_ = endpoints.transportProblem;
    workerApplyConfig(endpoints.enabled, endpoints.telemetry,
                      endpoints.actuation);
}

// ------------------------------------------------------------------ knobs

/** The identity gate tier for a knob locator: UUID text (36 with hyphens or
 *  32 bare hex digits) is taken as it is; any other text is digested. */
static nst_identity::Tier knobTierFor(std::string_view identity)
{
    size_t hex = 0;
    for (char c : identity)
    {
        if (std::isxdigit(static_cast<unsigned char>(c)))
        {
            ++hex;
        }
        else if (c != '-')
        {
            return nst_identity::Tier::FruSerial;
        }
    }
    const bool canonical = identity.size() == 36 && hex == 32;
    const bool bare = identity.size() == 32 && hex == 32;
    return canonical || bare ? nst_identity::Tier::DeviceUuid
                             : nst_identity::Tier::FruSerial;
}

bool NstModule::registerKnob(const std::string& devicePath,
                             const std::string& interface,
                             const std::string& propName,
                             const tal::nst::KnobMeta& meta,
                             tal::nst::KnobApply apply,
                             tal::nst::LoopPost post) noexcept
{
    bool accepted = false;
    DeferredLogs logs; // written only when there is no worker (Unloaded)
    contained(mutex_, counters_, [&] {
        const Key key{devicePath, interface, propName};
        std::lock_guard<std::mutex> lock(mutex_);
        // Each refusal has one reason, counted and logged by name.
        if (!apply)
        {
            refuseKnobLocked(key, KnobRefusal::NoApply, logs);
            return;
        }
        if (!post)
        {
            refuseKnobLocked(key, KnobRefusal::NoPost, logs);
            return;
        }
        if (meta.definition == nullptr)
        {
            refuseKnobLocked(key, KnobRefusal::NoDefinition, logs);
            return;
        }
        switch (catalogueState_)
        {
            case CatalogueState::Unloaded:
            case CatalogueState::Missing:
                refuseKnobLocked(key, KnobRefusal::NoCatalogue, logs);
                return;
            case CatalogueState::Loading:
            case CatalogueState::Loaded:
                break;
        }
        if (meta.identity.empty())
        {
            // C.8: declared before the device is discovered (nsmd declares
            // knobs at EM configuration time). Held by anchor path until a
            // record of that path carries the identity; a second declaration
            // of the same key replaces the first.
            const std::string anchor = meta.anchorPath.empty()
                                           ? devicePath
                                           : std::string(meta.anchorPath);
            for (auto it = heldKnobs_.begin(); it != heldKnobs_.end();)
            {
                it = it->second.key == key ? heldKnobs_.erase(it)
                                           : std::next(it);
            }
            heldKnobs_.emplace(anchor,
                               HeldKnob{key, meta.definition, std::move(apply),
                                        std::move(post)});
            ++counters_.knobsHeld;
            accepted = true;
            return;
        }
        if (catalogueState_ == CatalogueState::Loading)
        {
            pendingKnobs_.push_back(
                PendingKnob{key, meta.definition, std::string(meta.identity),
                            std::string(meta.anchorPath), std::move(apply),
                            std::move(post)});
            ++counters_.acceptedBeforeCatalogue;
            accepted = true;
            return;
        }
        accepted = mapKnobLocked(key, meta, std::move(apply), std::move(post),
                                 logs);
    });
    emitLogs(logs);
    return accepted;
}

const char* NstModule::knobRefusalName(KnobRefusal why) noexcept
{
    switch (why)
    {
        case KnobRefusal::NoApply:
            return "no_apply";
        case KnobRefusal::NoPost:
            return "no_post";
        case KnobRefusal::NoDefinition:
            return "no_definition";
        case KnobRefusal::NoCatalogue:
            return "no_catalogue";
        case KnobRefusal::SchemaUnknown:
            return "schema_unknown";
        case KnobRefusal::IdentityCollision:
            return "identity_collision";
        case KnobRefusal::InvalidIdentity:
            return "invalid_identity";
        case KnobRefusal::LocatorTaken:
            return "locator_taken";
        case KnobRefusal::Busy:
            return "busy";
        case KnobRefusal::Count:
            break;
    }
    return "unknown";
}

void NstModule::countKnobRefusalLocked(KnobRefusal why) noexcept
{
    ++counters_.knobsRefused;
    switch (why)
    {
        case KnobRefusal::NoApply:
            ++counters_.knobsRefusedNoApply;
            break;
        case KnobRefusal::NoPost:
            ++counters_.knobsRefusedNoPost;
            break;
        case KnobRefusal::NoDefinition:
            ++counters_.knobsRefusedNoDefinition;
            break;
        case KnobRefusal::NoCatalogue:
            ++counters_.knobsRefusedNoCatalogue;
            break;
        case KnobRefusal::SchemaUnknown:
            ++counters_.knobsRefusedSchemaUnknown;
            break;
        case KnobRefusal::IdentityCollision:
            ++counters_.knobsRefusedIdentityCollision;
            break;
        case KnobRefusal::InvalidIdentity:
            ++counters_.knobsRefusedInvalidIdentity;
            break;
        case KnobRefusal::LocatorTaken:
            ++counters_.knobsRefusedLocatorTaken;
            break;
        case KnobRefusal::Busy:
            ++counters_.knobsRefusedBusy;
            break;
        case KnobRefusal::Count:
            break;
    }
}

namespace
{
std::string knobRefusalLine(
    const std::tuple<std::string, std::string, std::string>& key,
    const char* reason)
{
    return "knob " + std::get<0>(key) + " " + std::get<1>(key) + " " +
           std::get<2>(key) + " refused: " + reason;
}
} // namespace

void NstModule::logKnobRefusalLocked(const Key& key, KnobRefusal why,
                                     DeferredLogs& logs)
{
    std::string text = knobRefusalLine(key, knobRefusalName(why));
    if (worker_)
    {
        // A queue push under mutex_, as every other post; the line is
        // written on the worker thread.
        worker_->post(
            [text = std::move(text)] { logLine(LogLevel::Warning, text); });
        return;
    }
    logs.push_back(DeferredLog{false, std::move(text)});
}

bool NstModule::mapKnobLocked(const Key& key, const tal::nst::KnobMeta& meta,
                              tal::nst::KnobApply apply,
                              tal::nst::LoopPost post, DeferredLogs& logs)
{
    const auto& [devicePath, interface, propName] = key;
    KnobReg reg;
    {
        // S6: the key already registered under another identity (a direct
        // re-register by the producer, or an anchor rebind) is un-announced
        // first: the post precedes the one that announces the new identity,
        // and the old device goes once its last sensor and knob are gone.
        // When the new registration is then refused, the key is left
        // unregistered, so the module's tables agree with the wire.
        if (const auto old = knobRegs_.find(key);
            old != knobRegs_.end() && old->second.identity != meta.identity)
        {
            if (worker_)
            {
                worker_->post([this, key, id = old->second.identity] {
                    workerUnregisterKnob(key, id);
                });
            }
            knobRegs_.erase(old);
        }
        const tal::nst::SchemaInfo* schema =
            tal::nst_catalogue::schemaInfo(meta.definition->schemaId);
        if (schema == nullptr)
        {
            // A generated knob constant always names a schema of the same
            // generated table; only a hand-written definition gets here.
            // Counted here; the line is written off the lock.
            refuseKnobLocked(key, KnobRefusal::SchemaUnknown, logs);
            return false;
        }
        const auto deviceId = deviceIds_.claim(meta.identity);
        if (!deviceId)
        {
            // Another identity already holds this 62-bit device id.
            refuseKnobLocked(key, KnobRefusal::IdentityCollision, logs);
            return false;
        }
        if (!knobPost_)
        {
            knobPost_ = post; // one producer process, one loop
        }
        // The tal::nst::KnobMeta views are the producer's; copied here (A.5).
        reg.definition = meta.definition;
        reg.identity = std::string(meta.identity);
        reg.anchorPath = meta.anchorPath.empty() ? devicePath
                                                 : std::string(meta.anchorPath);
        reg.apply = std::move(apply);
        reg.post = std::move(post);
        reg.deviceId = *deviceId;
        reg.schema = schema;
        knobRegs_[key] = reg;
        ++counters_.knobsRegistered;
        // Same ordering rule as the telemetry paths: queued under the lock.
        if (worker_)
        {
            worker_->post([this, key, reg] { workerRegisterKnob(key, reg); });
        }
    }
    return true;
}

void NstModule::unregisterKnob(const std::string& devicePath,
                               const std::string& interface,
                               const std::string& propName) noexcept
{
    contained(mutex_, counters_, [&] {
        const Key key{devicePath, interface, propName};
        std::lock_guard<std::mutex> lock(mutex_);
        if (std::erase_if(pendingKnobs_, [&](const PendingKnob& k) {
            return k.key == key;
        }) != 0)
        {
            return;
        }
        bool wasHeld = false;
        for (auto it = heldKnobs_.begin(); it != heldKnobs_.end();)
        {
            if (it->second.key == key)
            {
                it = heldKnobs_.erase(it);
                wasHeld = true;
            }
            else
            {
                ++it;
            }
        }
        if (wasHeld)
        {
            return; // never announced: nothing reached the worker
        }
        const auto it = knobRegs_.find(key);
        if (it == knobRegs_.end())
        {
            return;
        }
        const std::string identity = it->second.identity;
        knobRegs_.erase(it);
        if (worker_)
        {
            worker_->post(
                [this, key, identity] { workerUnregisterKnob(key, identity); });
        }
    });
}

void NstModule::workerRegisterKnob(const Key& key, const KnobReg& reg) noexcept
{
    if (!nst_ || !knobs_)
    {
        return;
    }
    const tal::nst::KnobDefinition& def = *reg.definition;
    if (!def.announce)
    {
        // Catalog policy: the knob is known (read-out, documents) but
        // not offered over NST; its apply never runs.
        logLine(LogLevel::Info, "knob " + std::get<0>(key) + " " +
                                    std::get<2>(key) + " (" +
                                    (def.name != nullptr ? def.name : "") +
                                    ") registered, not announced");
        publishReadouts();
        return;
    }
    auto* entry = deviceFor(reg.identity, reg.deviceId, *reg.schema);
    if (entry == nullptr)
    {
        return;
    }
    nst_knobs::KnobMeta meta;
    meta.type =
        static_cast<nst_knobs::KnobType>(static_cast<uint16_t>(def.type));
    meta.device = nst_knobs::Identity{knobTierFor(reg.identity), reg.identity};
    // One knob of a type per device, located by URN and hardware UUID; the
    // index is omitted (spec 1.5 14.6.1), never a variant selector.
    meta.index = kLocatorIndexOmitted;
    tal::nst::KnobApply apply = reg.apply;
    const nst_knobs::KnobRegistration result = knobs_->registerKnob(
        key, meta, *entry->device, [apply](float value, nst_knobs::Done done) {
        apply(static_cast<double>(value), [done](tal::nst::KnobStatus s) {
            done(static_cast<nst_knobs::Status>(static_cast<int>(s)));
        });
    });
    if (result != nst_knobs::KnobRegistration::Ok)
    {
        // The knob core's one reason: counted under mutex_ as the module's
        // own refusals are, counted as a registration failure as before,
        // and logged here with the key (worker thread, no lock held). The
        // reasons the module cannot reach are mapped too, so a new core
        // reason never goes uncounted.
        KnobRefusal why = KnobRefusal::InvalidIdentity;
        switch (result)
        {
            case nst_knobs::KnobRegistration::LocatorTaken:
                why = KnobRefusal::LocatorTaken;
                break;
            case nst_knobs::KnobRegistration::Busy:
                why = KnobRefusal::Busy;
                break;
            case nst_knobs::KnobRegistration::NoApply:
                why = KnobRefusal::NoApply;
                break;
            case nst_knobs::KnobRegistration::InvalidIdentity:
            case nst_knobs::KnobRegistration::Ok:
                break;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            countKnobRefusalLocked(why);
        }
        countFailure(Fail::Registration);
        logLine(LogLevel::Warning,
                knobRefusalLine(key, nst_knobs::knobRegistrationName(result)));
        return;
    }
    entry->knobKeys.insert(key);
    logLine(LogLevel::Info,
            "knob announced " + std::get<0>(key) + " " + std::get<2>(key) +
                " as " + (def.name != nullptr ? def.name : "") + " (type " +
                std::to_string(static_cast<uint16_t>(def.type)) + ")");
    publishReadouts();
}

void NstModule::workerUnregisterKnob(const Key& key,
                                     const std::string& identity) noexcept
{
    if (knobs_)
    {
        try
        {
            knobs_->unregisterKnob(key);
        }
        catch (const std::exception& e)
        {
            failure(Fail::Registration,
                    std::string("knob remove: ") + e.what());
        }
        publishReadouts();
    }
    if (auto it = devices_.find(identity); it != devices_.end())
    {
        it->second.knobKeys.erase(key);
    }
    workerRemoveDevice(identity);
}

std::optional<nst_knobs::Counters> NstModule::knobCounters() const
{
    std::shared_ptr<nst_knobs::KnobRegistry> knobs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        knobs = knobs_;
    }
    if (!knobs)
    {
        return std::nullopt;
    }
    return knobs->counters(); // the registry has its own lock
}

void NstModule::success() noexcept
{
    consecutiveFailures_ = 0;
    addedSinceSuccess_ = 0;
    sendFailing_ = false;
    recoveryBackoff_ = kRecoveryInitial;
    publishState();
}

void NstModule::countFailure(Fail kind) noexcept
{
    ++failures_[static_cast<size_t>(kind)];
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++counters_.failures;
    }
}

void NstModule::failure(Fail kind, std::string_view what) noexcept
{
    countFailure(kind);
    if (kind == Fail::AddValue || kind == Fail::DispatchRejected ||
        kind == Fail::DispatchThrew)
    {
        if (++consecutiveFailures_ >= kMaxConsecutiveFailures && !suspended_)
        {
            suspended_ = true;
            setPending(false);
            worker_->armRecovery(recoveryBackoff_);
            logLine(
                LogLevel::Error,
                std::to_string(consecutiveFailures_) +
                    " consecutive failures, streaming suspended, recovery in " +
                    std::to_string(
                        std::chrono::duration_cast<std::chrono::seconds>(
                            recoveryBackoff_)
                            .count()) +
                    " s");
            recoveryBackoff_ = std::min(recoveryBackoff_ * 2, kRecoveryMax);
            publishState();
        }
    }
    if (shouldLog(kind))
    {
        logLine(LogLevel::Error,
                std::string(failName(static_cast<size_t>(kind))) + " failed (" +
                    std::to_string(failures_[static_cast<size_t>(kind)]) +
                    " so far): " + std::string{what});
    }
}

bool NstModule::shouldLog(Fail kind) noexcept
{
    const auto now = nowMs();
    auto& last = lastLogMs_[static_cast<size_t>(kind)];
    if (last != 0 && now - last < static_cast<uint64_t>(kLogRateLimit.count()))
    {
        return false;
    }
    last = now;
    return true;
}

uint64_t NstModule::nowMs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

::nst::Nst::Precision NstModule::precisionFor(const std::string& type)
{
    using P = ::nst::Nst::Precision;
    if (type == "float64")
    {
        return P::FLOAT64;
    }
    if (type == "int16")
    {
        return P::INT16;
    }
    if (type == "uint16")
    {
        return P::UINT16;
    }
    if (type == "int32")
    {
        return P::INT32;
    }
    if (type == "uint32")
    {
        return P::UINT32;
    }
    if (type == "byte")
    {
        return P::BYTE;
    }
    if (type == "bool")
    {
        return P::BOOL;
    }
    return P::FLOAT32;
}

/** double -> integer wire type, saturating at the type's limits (a cast of
 *  an out-of-range double is undefined behavior, not a wrap). NaN never
 *  gets here (updateTelemetry drops it). */
template <typename T>
static T saturate(double v, bool& saturated)
{
    constexpr double lo = static_cast<double>(std::numeric_limits<T>::min());
    constexpr double hi = static_cast<double>(std::numeric_limits<T>::max());
    if (v < lo)
    {
        saturated = true;
        return std::numeric_limits<T>::min();
    }
    if (v > hi)
    {
        saturated = true;
        return std::numeric_limits<T>::max();
    }
    return static_cast<T>(v);
}

::nst::Reading::Precision NstModule::valueFor(::nst::Nst::Precision p, double v,
                                              bool& saturated)
{
    // Each case selects the matching ::nst::Reading::Precision member, i.e.
    // the wire value table (zapp.fbs InstanceReadings<Type>.values).
    using P = ::nst::Nst::Precision;
    switch (p)
    {
        case P::FLOAT64:
            return v;
        case P::INT16:
            return saturate<int16_t>(v, saturated);
        case P::UINT16:
            return saturate<uint16_t>(v, saturated);
        case P::INT32:
            return saturate<int32_t>(v, saturated);
        case P::UINT32:
            return saturate<uint32_t>(v, saturated);
        case P::BYTE:
            return saturate<uint8_t>(v, saturated);
        case P::BOOL:
            return v != 0.0;
        default:
            // float32: a double outside float range becomes +/-inf, which
            // the wire float32 represents; not a narrowing of an integer.
            return static_cast<float>(v);
    }
}

std::optional<double>
    NstModule::toDouble(const nv::sensor_aggregation::DbusVariantType& v)
{
    return std::visit([](const auto& x) -> std::optional<double> {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_arithmetic_v<T>)
        {
            return static_cast<double>(x);
        }
        else
        {
            return std::nullopt;
        }
    }, v);
}

// ------------------------------------------------------ URN text

std::string NstModule::urnUuidString(uint32_t schemaId, uint64_t deviceId)
{
    // wire layout (libnst make_device_urn, rel/0.4.x e8479dd6): the three
    // little-endian DeviceURN fields, taken as the 16 bytes they are on the
    // wire, form a UUIDv8. The version nibble 1000b is byte 6 (bits 23..20
    // of the schema field, the schema id split around it) and the RFC 4122
    // variant 10b is the top of byte 8 (bits 7..6 of the device field, the
    // 62-bit device id split around it).
    const uint32_t schema = ((schemaId >> 20) << 24) | 0x00800000u |
                            (schemaId & 0x000FFFFFu);
    const uint64_t id = deviceId & nst_identity::deviceIdMask;
    const uint64_t dev = ((id >> 6) << 8) | 0x80u | (id & 0x3Fu);
    // The text is the 16 wire bytes in order, as libnst writes the device
    // keys of its schema database dump.
    std::array<uint8_t, 16> bytes{};
    for (size_t i = 0; i < 4; ++i)
    {
        bytes[i] = static_cast<uint8_t>(nst_identity::ianaNvidia >> (8 * i));
        bytes[4 + i] = static_cast<uint8_t>(schema >> (8 * i));
    }
    for (size_t i = 0; i < 8; ++i)
    {
        bytes[8 + i] = static_cast<uint8_t>(dev >> (8 * i));
    }
    std::string out;
    out.reserve(36);
    char hex[3];
    for (size_t i = 0; i < bytes.size(); ++i)
    {
        if (i == 4 || i == 6 || i == 8 || i == 10)
        {
            out += '-';
        }
        std::snprintf(hex, sizeof(hex), "%02x", bytes[i]);
        out += hex;
    }
    return out;
}

// -------------------------------------------------- device read-out

std::map<std::string, tal::nst::DeviceReadout> NstModule::readoutsLocked() const
{
    std::map<std::string, tal::nst::DeviceReadout> out;
    const std::string revision = tal::nst_catalogue::revision();
    // deviceId is DeviceDetail.id (the join key to the device's Redfish
    // resource) and serialNumber is DeviceDetail.serial_number, as the
    // worker last published them; the identity until the producer
    // describes the device.
    const auto detailOf = [this](const std::string& identity) {
        const auto d = detailViews_.find(identity);
        return d != detailViews_.end() ? d->second : DetailView{identity, {}};
    };
    const auto deviceOf = [&](const std::string& identity, uint32_t schemaId,
                              uint64_t deviceId) -> tal::nst::DeviceReadout& {
        auto [it, inserted] = out.try_emplace(identity);
        if (inserted)
        {
            tal::nst::DeviceReadout& r = it->second;
            r.identity = identity;
            r.schemaId = schemaId;
            r.deviceUuidv8 = urnUuidString(schemaId, deviceId);
            const DetailView d = detailOf(identity);
            r.deviceId = d.id;
            r.serialNumber = d.serialNumber;
            r.catalogueRevision = revision;
        }
        return it->second;
    };
    for (const auto& [key, reg] : registry_)
    {
        tal::nst::DeviceReadout& r = deviceOf(
            reg->meta.identity.value, reg->schema->schemaId, reg->deviceId);
        r.sensorIds.push_back(static_cast<int32_t>(reg->sensorId));
        r.sensorPeriodsMs.push_back(reg->meta.periodMs);
    }
    for (const auto& [key, reg] : knobRegs_)
    {
        const tal::nst::KnobDefinition& def = *reg.definition;
        if (!def.announce)
        {
            continue; // known to the catalog, not offered over NST
        }
        deviceOf(reg.identity, def.schemaId, reg.deviceId)
            .knobs.push_back(tal::nst::KnobReadout{
                def.type == tal::nst::KnobType::CPUPower ? "CPUPower"
                                                         : "GPUPower",
                kLocatorIndexOmitted});
    }
    for (auto& [identity, r] : out)
    {
        // Sorted by sensor id, each period staying beside its id.
        std::vector<std::pair<int32_t, uint32_t>> sensors;
        sensors.reserve(r.sensorIds.size());
        for (size_t i = 0; i < r.sensorIds.size(); ++i)
        {
            sensors.emplace_back(r.sensorIds[i], r.sensorPeriodsMs[i]);
        }
        std::sort(sensors.begin(), sensors.end());
        for (size_t i = 0; i < sensors.size(); ++i)
        {
            r.sensorIds[i] = sensors[i].first;
            r.sensorPeriodsMs[i] = sensors[i].second;
        }
        std::sort(
            r.knobs.begin(), r.knobs.end(),
            [](const tal::nst::KnobReadout& a, const tal::nst::KnobReadout& b) {
            return std::tie(a.type, a.locatorIndex) <
                   std::tie(b.type, b.locatorIndex);
        });
    }
    return out;
}

std::vector<tal::nst::DeviceReadout> NstModule::nstDevices() const noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto readouts = readoutsLocked();
        std::vector<tal::nst::DeviceReadout> out;
        out.reserve(readouts.size());
        for (auto& [identity, r] : readouts)
        {
            out.push_back(std::move(r));
        }
        return out;
    }
    catch (...)
    {
        return {};
    }
}

std::optional<tal::nst::DeviceReadout>
    NstModule::nstDevice(std::string_view identity) const noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto readouts = readoutsLocked();
        const auto it = readouts.find(std::string(identity));
        if (it == readouts.end())
        {
            return std::nullopt;
        }
        return std::move(it->second);
    }
    catch (...)
    {
        return std::nullopt;
    }
}

void NstModule::onNstDeviceChanged(tal::nst::DeviceReadoutChanged cb,
                                   tal::nst::LoopPost post) noexcept
{
    contained(mutex_, counters_, [&] {
        // Producer thread: the subscriber is stored under mutex_ and the
        // replay is one worker post (a queue push, as every other post);
        // the log line is written after the lock.
        DeferredLogs logs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool had = readoutSubscriber_.has_value();
            if (!cb || !post)
            {
                readoutSubscriber_.reset();
                logs.push_back(
                    {false, had ? std::string("read-out subscription cleared")
                                : std::string("read-out subscription refused: "
                                              "empty callback or post")});
                if (worker_)
                {
                    worker_->post([this] { publishedReadouts_.clear(); });
                }
            }
            else
            {
                readoutSubscriber_ = ReadoutSubscriber{std::move(cb),
                                                       std::move(post)};
                if (had)
                {
                    logs.push_back(
                        {false, "read-out subscriber replaced: one subscriber "
                                "per process, the earlier callback receives "
                                "nothing further"});
                }
                // Replay on the worker, in order with later changes: it
                // forgets what the earlier subscriber was told and reports
                // every current device. Before namespaceInit there is no
                // worker and no device; the first publish after the
                // catalog read reports everything.
                if (worker_)
                {
                    worker_->post([this] {
                        publishedReadouts_.clear();
                        publishReadouts();
                    });
                }
            }
        }
        emitLogs(logs);
    });
}

// ---------------------------------------------------------- participant

std::optional<tal::nst::ParticipantReadout>
    NstModule::nstParticipant() const noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return participant_;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

void NstModule::onNstParticipantChanged(tal::nst::ParticipantChanged cb,
                                        tal::nst::LoopPost post) noexcept
{
    contained(mutex_, counters_, [&] {
        DeferredLogs logs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool had = participantSubscriber_.has_value();
            if (!cb || !post)
            {
                participantSubscriber_.reset();
                logs.push_back(
                    {false,
                     had ? std::string("participant subscription cleared")
                         : std::string("participant subscription refused: "
                                       "empty callback or post")});
            }
            else
            {
                participantSubscriber_ = ParticipantSubscriber{
                    std::move(cb), std::move(post), std::nullopt};
                if (had)
                {
                    logs.push_back({false, "participant subscriber replaced: "
                                           "one subscriber per process"});
                }
                // Replay on the worker, in order with later changes.
                if (worker_)
                {
                    worker_->post([this] { publishParticipant(true); });
                }
            }
        }
        emitLogs(logs);
    });
}

tal::nst::ParticipantReadout NstModule::participantNow() const noexcept
{
    // Three states and a Reason: Stopped says why in reason (Disabled,
    // SettingsNotRead, LibraryNotReady); Running covers every state in
    // which the module sends or retries by itself, connected telling
    // which; Failed is a stored configuration this producer cannot use or
    // a library that is gone. IngressUnavailable is a gateway reason and
    // is never derived here.
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    tal::nst::ParticipantReadout r;
    if (!nst_)
    {
        if (libraryLost_ || libraryFailed_)
        {
            // The worker ended and released the library, or the library
            // could not be created: a daemon restart is needed.
            r.state = S::Failed;
            r.reason = R::LibraryLost;
        }
        else
        {
            r.state = S::Stopped;
            r.reason = R::LibraryNotReady;
        }
        return r;
    }
    if (!settingsRead_)
    {
        // No settings reply applied yet; a failed read is retried and
        // stays in this row.
        r.state = S::Stopped;
        r.reason = R::SettingsNotRead;
        return r;
    }
    if (!enabled_)
    {
        r.state = S::Stopped;
        r.reason = R::Disabled;
        return r;
    }
    if (!lastSettingsProblem_.empty())
    {
        r.state = S::Failed;
        r.reason = lastSettingsTransport_ ? R::TransportNotAllowed
                                          : R::InvalidConfiguration;
        return r;
    }
    if (applyRejected_)
    {
        // The library refused the configuration; the next settings read
        // tries it again. Before the no-destination row: a destination the
        // library rejected on the first apply never became endpoint_.
        r.state = S::Failed;
        r.reason = R::InvalidConfiguration;
        return r;
    }
    if (endpoint_.empty())
    {
        r.state = S::Failed;
        r.reason = R::InvalidConfiguration;
        return r;
    }
    if (suspended_ || sendFailing_)
    {
        // Retried by the module itself: Running, not connected.
        r.state = S::Running;
        r.reason = R::None;
        r.connected = false;
        return r;
    }
    // active_ follows enabled_ and the endpoint on every apply, so from
    // here the configuration is applied and sends reach the endpoint.
    r.state = S::Running;
    r.reason = R::None;
    r.connected = active_;
    return r;
}

void NstModule::publishParticipant(bool replay) noexcept
{
    const tal::nst::ParticipantReadout now = participantNow();
    const bool moved = now != lastParticipant_;
    if (moved)
    {
        lastParticipant_ = now;
    }
    if (!moved && !replay)
    {
        return;
    }
    std::optional<ParticipantSubscriber> subscriber;
    try
    {
        std::lock_guard<std::mutex> lock(mutex_);
        participant_ = lastParticipant_;
        if (participantSubscriber_)
        {
            // A replay of what this subscriber already received (a change
            // posted between its subscription and the replay job) is not
            // posted twice: one callback per visible change.
            if (!moved && participantSubscriber_->delivered == lastParticipant_)
            {
                return;
            }
            participantSubscriber_->delivered = lastParticipant_;
            subscriber = participantSubscriber_;
        }
    }
    catch (...)
    {
        return;
    }
    if (!subscriber)
    {
        return;
    }
    // Outside mutex_: the producer's post is its own queue push, the
    // callback runs later on the producer's loop, never here.
    try
    {
        subscriber->post([cb = subscriber->callback,
                          readout = lastParticipant_] { cb(readout); });
    }
    catch (const std::exception& e)
    {
        logLine(LogLevel::Warning,
                std::string("participant read-out not posted to the "
                            "producer's loop: ") +
                    e.what());
    }
}

void NstModule::publishReadouts() noexcept
{
    std::map<std::string, tal::nst::DeviceReadout> now;
    std::optional<ReadoutSubscriber> subscriber;
    try
    {
        std::lock_guard<std::mutex> lock(mutex_);
        now = readoutsLocked();
        ++counters_.readoutUpdates;
        subscriber = readoutSubscriber_;
    }
    catch (const std::exception& e)
    {
        logLine(LogLevel::Warning,
                std::string("read-out not computed: ") + e.what());
        return;
    }
    if (!subscriber)
    {
        publishedReadouts_.clear(); // nobody was told anything
        return;
    }
    // One callback per device whose readout differs from what the
    // subscriber was last told: removals first, then appearances and
    // changes, each with the complete current lists.
    struct Change
    {
        tal::nst::DeviceReadout readout;
        bool removed;
    };
    std::vector<Change> changes;
    for (const auto& [identity, last] : publishedReadouts_)
    {
        if (!now.contains(identity))
        {
            changes.push_back({last, true});
        }
    }
    for (const auto& [identity, readout] : now)
    {
        const auto it = publishedReadouts_.find(identity);
        if (it == publishedReadouts_.end() || it->second != readout)
        {
            changes.push_back({readout, false});
        }
    }
    publishedReadouts_ = std::move(now);
    // Outside mutex_: the producer's post is its own queue push, and the
    // callback itself runs later on the producer's loop, never here.
    uint64_t posted = 0;
    uint64_t failed = 0;
    std::string firstError;
    for (Change& change : changes)
    {
        const std::string identity = change.readout.identity;
        try
        {
            subscriber->post(
                [cb = subscriber->callback, readout = std::move(change.readout),
                 removed = change.removed] { cb(readout, removed); });
            ++posted;
        }
        catch (const std::exception& e)
        {
            ++failed;
            if (firstError.empty())
            {
                firstError = e.what();
            }
            if (!change.removed)
            {
                // not told after all: the next publish reports it again
                publishedReadouts_.erase(identity);
            }
        }
    }
    if (posted != 0 || failed != 0)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        counters_.readoutCallbacks += posted;
        counters_.readoutPostFailed += failed;
    }
    if (failed != 0)
    {
        logLine(LogLevel::Warning,
                "read-out: " + std::to_string(failed) +
                    " change callback(s) not posted to the producer's loop: " +
                    firstError);
    }
}

} // namespace tal
