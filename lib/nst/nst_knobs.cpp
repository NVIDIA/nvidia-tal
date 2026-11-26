// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#include "nst_knobs.hpp"

#include <openssl/evp.h>

#include <phosphor-logging/lg2.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <exception>
#include <future>
#include <memory>
#include <stdexcept>
#include <utility>

namespace nst_knobs
{

static int hexValue(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

static std::array<uint8_t, 16> parseUuidText(const std::string& text)
{
    // RFC 4122 text order: hex pairs left to right, hyphens ignored. The
    // canonical form has hyphens at positions 8, 13, 18 and 23; bare 32-digit
    // text is accepted as well. Nothing else is.
    std::array<uint8_t, 16> out{};
    size_t nibbles = 0;
    for (size_t i = 0; i < text.size(); ++i)
    {
        const char c = text[i];
        if (c == '-')
        {
            if (!(i == 8 || i == 13 || i == 18 || i == 23) || text.size() != 36)
            {
                throw std::invalid_argument("uuid text: misplaced '-' in '" +
                                            text + "'");
            }
            continue;
        }
        const int v = hexValue(c);
        if (v < 0)
        {
            throw std::invalid_argument("uuid text: non-hex character in '" +
                                        text + "'");
        }
        if (nibbles >= 32)
        {
            throw std::invalid_argument("uuid text: too long '" + text + "'");
        }
        auto& byte = out[nibbles / 2];
        byte = static_cast<uint8_t>((byte << 4) | static_cast<uint8_t>(v));
        ++nibbles;
    }
    if (nibbles != 32)
    {
        throw std::invalid_argument("uuid text: expected 32 hex digits in '" +
                                    text + "'");
    }
    return out;
}

static std::array<uint8_t, 16> digest16(const std::string& text)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int len = 0;
    if (EVP_Digest(text.data(), text.size(), digest.data(), &len, EVP_sha256(),
                   nullptr) != 1 ||
        len < 16)
    {
        throw std::runtime_error("nst knobs: SHA-256 failed");
    }
    std::array<uint8_t, 16> out{};
    for (size_t i = 0; i < out.size(); ++i)
    {
        out[i] = digest[i];
    }
    return out;
}

namespace
{
/** Shared between the waiting library thread and the Done handed to Apply.
 *  Done may fire after the waiter has given up (timeout); the shared_ptr
 *  keeps the promise alive for that late, ignored, completion. */
struct Pending
{
    std::promise<Status> promise;
    std::atomic<bool> completed{false};

    void complete(Status status) noexcept
    {
        if (completed.exchange(true))
        {
            return; // second done(): ignored
        }
        try
        {
            promise.set_value(status);
        }
        catch (...)
        {}
    }
};

} // namespace

std::array<uint8_t, 16> locatorUuid(const Identity& identity)
{
    if (identity.value.empty())
    {
        throw std::invalid_argument("nst knobs: empty identity value");
    }
    if (identity.tier == nst_identity::Tier::DeviceUuid)
    {
        return parseUuidText(identity.value);
    }
    return digest16(identity.value);
}

::nst::DeviceLocator makeLocator(const KnobMeta& meta)
{
    return ::nst::DeviceLocator{locatorUuid(meta.device), meta.index};
}

::nst::ActuationStatus toActuationStatus(Status status) noexcept
{
    switch (status)
    {
        case Status::Ok:
            return ::nst::ActuationStatus::OK;
        case Status::InvalidValue:
            return ::nst::ActuationStatus::INVALID_VALUE;
        case Status::Failed:
            return ::nst::ActuationStatus::FAILED;
        case Status::Unsupported:
            return ::nst::ActuationStatus::UNSUPPORTED;
        case Status::InvalidKnob:
            return ::nst::ActuationStatus::INVALID_KNOB;
        case Status::Timeout:
            return ::nst::ActuationStatus::FAILED;
        case Status::Count:
            break;
    }
    return ::nst::ActuationStatus::INTERNAL_ERROR;
}

::nst::KnobType toNstKnobType(KnobType type) noexcept
{
    return static_cast<::nst::KnobType>(static_cast<uint16_t>(type));
}

const char* statusName(Status status) noexcept
{
    switch (status)
    {
        case Status::Ok:
            return "Ok";
        case Status::InvalidValue:
            return "InvalidValue";
        case Status::Failed:
            return "Failed";
        case Status::Unsupported:
            return "Unsupported";
        case Status::InvalidKnob:
            return "InvalidKnob";
        case Status::Timeout:
            return "Timeout";
        case Status::Count:
            break;
    }
    return "?";
}

// ------------------------------------------------------------- KnobRegistry

KnobRegistry::KnobRegistry(Channel& channel, Post post,
                           std::chrono::milliseconds applyTimeout) :
    channel_(channel), post_(std::move(post)), timeout_(applyTimeout)
{}

::nst::PowerKnobCallback KnobRegistry::callback()
{
    return [this](const ::nst::DeviceLocator& locator, float watts) {
        return onRequest(locator, watts);
    };
}

const char* knobRegistrationName(KnobRegistration r) noexcept
{
    switch (r)
    {
        case KnobRegistration::Ok:
            return "ok";
        case KnobRegistration::NoApply:
            return "no_apply";
        case KnobRegistration::InvalidIdentity:
            return "invalid_identity";
        case KnobRegistration::LocatorTaken:
            return "locator_taken";
        case KnobRegistration::Busy:
            return "busy";
    }
    return "unknown";
}

KnobRegistration KnobRegistry::registerKnob(const Key& key,
                                            const KnobMeta& meta,
                                            ::nst::Device& device, Apply apply)
{
    if (!apply)
    {
        return KnobRegistration::NoApply;
    }
    ::nst::DeviceLocator locator{};
    try
    {
        locator = makeLocator(meta);
    }
    catch (const std::exception&)
    {
        return KnobRegistration::InvalidIdentity;
    }

    Table& t = *table_;
    ::nst::Device* previousDevice = nullptr;
    ::nst::KnobType previousType{};
    bool reannouncePrevious = false;
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        if (auto taken = t.byLocator.find(locator);
            taken != t.byLocator.end() && taken->second != key)
        {
            // same device/index already behind another key
            return KnobRegistration::LocatorTaken;
        }
        if (auto old = t.knobs.find(key); old != t.knobs.end())
        {
            if (old->second.busy)
            {
                // A request is in flight on the old knob: keep it until its
                // Done fires rather than lose track of the busy state.
                ++t.counters.refusedBusyRegistration;
                return KnobRegistration::Busy;
            }
            // Replacing: if the old knob sat on another (device, type) that
            // group must be announced again without it.
            previousDevice = old->second.device;
            previousType = toNstKnobType(old->second.meta.type);
            reannouncePrevious = previousDevice != &device ||
                                 old->second.meta.type != meta.type;
            t.byLocator.erase(old->second.locator);
            t.knobs.erase(old);
        }
        Knob knob;
        knob.meta = meta;
        knob.device = &device;
        knob.locator = locator;
        knob.apply = std::move(apply);
        knob.generation = ++t.generation;
        t.knobs.emplace(key, std::move(knob));
        t.byLocator.emplace(locator, key);
    }
    if (reannouncePrevious && previousDevice != nullptr)
    {
        std::unique_lock<std::mutex> lock(t.mutex);
        announceLocked(lock, *previousDevice, previousType);
    }
    std::unique_lock<std::mutex> lock(t.mutex);
    announceLocked(lock, device, toNstKnobType(meta.type));
    return KnobRegistration::Ok;
}

void KnobRegistry::unregisterKnob(const Key& key)
{
    Table& t = *table_;
    ::nst::Device* device = nullptr;
    ::nst::KnobType type{};
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        auto it = t.knobs.find(key);
        if (it == t.knobs.end())
        {
            return;
        }
        device = it->second.device;
        type = toNstKnobType(it->second.meta.type);
        t.byLocator.erase(it->second.locator);
        t.knobs.erase(it);
    }
    if (device != nullptr)
    {
        std::unique_lock<std::mutex> lock(t.mutex);
        announceLocked(lock, *device, type);
    }
}

void KnobRegistry::announceLocked(std::unique_lock<std::mutex>& lock,
                                  ::nst::Device& device, ::nst::KnobType type)
{
    Table& t = *table_;
    std::vector<::nst::DeviceLocator> locators;
    for (const auto& [key, knob] : t.knobs)
    {
        if (knob.device == &device && toNstKnobType(knob.meta.type) == type)
        {
            locators.push_back(knob.locator);
        }
    }
    // The library may announce synchronously and its I/O thread may be in
    // onRequest() at the same time: never call the channel with our lock.
    lock.unlock();
    bool failed = false;
    try
    {
        channel_.setKnobs(device, type, std::move(locators), callback());
    }
    catch (...)
    {
        failed = true;
    }
    lock.lock();
    if (failed)
    {
        ++t.counters.announceFailed;
    }
}

bool KnobRegistry::applyEndpoint(const std::string& url) noexcept
{
    Table& t = *table_;
    try
    {
        channel_.setEndpoint(url);
        endpoint_ = url;
    }
    catch (...)
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        ++t.counters.announceFailed;
        return false;
    }
    if (url.empty())
    {
        return true;
    }
    // libnst main now drops every knob when the actuation
    // endpoint is set empty, so a later endpoint starts with none: announce
    // every (device, type) group we still hold.
    std::vector<std::pair<::nst::Device*, ::nst::KnobType>> groups;
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        for (const auto& [key, knob] : t.knobs)
        {
            std::pair<::nst::Device*, ::nst::KnobType> g{
                knob.device, toNstKnobType(knob.meta.type)};
            if (std::find(groups.begin(), groups.end(), g) == groups.end())
            {
                groups.push_back(g);
            }
        }
    }
    for (auto& [device, type] : groups)
    {
        std::unique_lock<std::mutex> lock(t.mutex);
        announceLocked(lock, *device, type);
    }
    return true;
}

::nst::ActuationStatus
    KnobRegistry::onRequest(const ::nst::DeviceLocator& locator,
                            float watts) noexcept
{
    // Runs on libnst's actuation I/O thread: short, never throws, never
    // applies here. The wait below blocks only this thread (option B: the
    // controller gets the device result, the daemon loop is never blocked).
    Table& t = *table_;
    Apply apply;
    Key key;
    size_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(t.mutex);
        ++t.counters.received;
        auto byLoc = t.byLocator.find(locator);
        if (byLoc == t.byLocator.end())
        {
            ++t.counters.unknownLocator;
            ++t.counters.perStatus[static_cast<size_t>(Status::InvalidKnob)];
            return toActuationStatus(Status::InvalidKnob);
        }
        key = byLoc->second;
        auto it = t.knobs.find(key);
        if (it == t.knobs.end())
        {
            ++t.counters.unknownLocator;
            ++t.counters.perStatus[static_cast<size_t>(Status::InvalidKnob)];
            return toActuationStatus(Status::InvalidKnob);
        }
        if (it->second.busy)
        {
            // Library actuation thread, never the producer's: a line per
            // refusal is the field evidence for a knob whose earlier
            // request has not completed (bench, 15 Nov 2026).
            ++t.counters.refusedBusy;
            ++t.counters.perStatus[static_cast<size_t>(Status::Failed)];
            lg2::warning(
                "NST: knob {PATH} {PROP} request refused: an earlier request is still running",
                "PATH", std::get<0>(key), "PROP", std::get<2>(key));
            return toActuationStatus(Status::Failed);
        }
        // This request now holds the knob under its own token: a Done of
        // an earlier request on the same knob (a setter calling done()
        // twice) no longer matches and cannot free it.
        it->second.busy = true;
        generation = ++t.generation;
        it->second.generation = generation;
        apply = it->second.apply; // copy: the job must not touch the table
    }

    auto pending = std::make_shared<Pending>();
    std::future<Status> future;
    try
    {
        future = pending->promise.get_future();
    }
    catch (...)
    {
        release(t, key, generation);
        std::lock_guard<std::mutex> lock(t.mutex);
        ++t.counters.perStatus[static_cast<size_t>(Status::Failed)];
        return toActuationStatus(Status::Failed);
    }

    // The knob is freed by this Done and nowhere else: a timed-out request
    // keeps it busy until the setter really finishes. The Done owns a weak
    // reference to the table, not to the registry: a registry destroyed
    // while a setter is still running leaves the table alive until the
    // Done has released the knob.
    Done done = [pending, table = std::weak_ptr<Table>(table_), key,
                 generation](Status status) {
        pending->complete(status);
        if (auto t = table.lock())
        {
            release(*t, key, generation);
        }
    };
    bool posted = true;
    try
    {
        post_([apply = std::move(apply), watts, done]() {
            // Daemon loop. Apply is the daemon's own setter; if it throws the
            // request fails instead of the exception reaching the loop.
            try
            {
                apply(watts, done);
            }
            catch (...)
            {
                done(Status::Failed);
            }
        });
    }
    catch (...)
    {
        posted = false;
        lg2::warning(
            "NST: knob {PATH} {PROP} request not posted to the producer's loop",
            "PATH", std::get<0>(key), "PROP", std::get<2>(key));
        done(Status::Failed); // frees the knob
    }

    Status status = Status::Failed;
    if (posted)
    {
        try
        {
            if (future.wait_for(timeout_) == std::future_status::ready)
            {
                status = future.get();
            }
            else
            {
                status = Status::Timeout;
                pending->complete(Status::Timeout); // late done() is ignored
            }
        }
        catch (...)
        {
            status = Status::Failed;
        }
    }

    std::lock_guard<std::mutex> lock(t.mutex);
    if (!posted)
    {
        ++t.counters.postFailed;
    }
    if (status == Status::Timeout)
    {
        ++t.counters.timeouts;
    }
    if (status == Status::Ok)
    {
        ++t.counters.applied;
    }
    const auto idx = static_cast<size_t>(status);
    if (idx < t.counters.perStatus.size())
    {
        ++t.counters.perStatus[idx];
    }
    return toActuationStatus(status);
}

void KnobRegistry::release(Table& table, const Key& key,
                           size_t generation) noexcept
{
    std::lock_guard<std::mutex> lock(table.mutex);
    auto it = table.knobs.find(key);
    if (it != table.knobs.end() && it->second.generation == generation)
    {
        it->second.busy = false;
    }
}

Counters KnobRegistry::counters() const
{
    std::lock_guard<std::mutex> lock(table_->mutex);
    return table_->counters;
}

size_t KnobRegistry::size() const
{
    std::lock_guard<std::mutex> lock(table_->mutex);
    return table_->knobs.size();
}

std::optional<Key>
    KnobRegistry::keyFor(const ::nst::DeviceLocator& locator) const
{
    std::lock_guard<std::mutex> lock(table_->mutex);
    auto it = table_->byLocator.find(locator);
    if (it == table_->byLocator.end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::optional<::nst::DeviceLocator>
    KnobRegistry::locatorFor(const Key& key) const
{
    std::lock_guard<std::mutex> lock(table_->mutex);
    auto it = table_->knobs.find(key);
    if (it == table_->knobs.end())
    {
        return std::nullopt;
    }
    return it->second.locator;
}

} // namespace nst_knobs
