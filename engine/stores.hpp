// SPDX-License-Identifier: AGPL-3.0-only
//
// The stores the core persists through. Consoles and users go to the SD card
// as records of the core's own RecordStore, which writes atomically. Each
// store keeps its rows in memory and rewrites its whole record on every
// change: there are a handful of rows, and a failed write leaves the
// previous file in place.
//
// Secrets (pairing keys, PSN tokens) are written in the clear. The Switch
// offers homebrew no keychain; the SD card is the trust boundary, as it is
// for every other Switch client.

#pragma once

#include "engine.hpp"

#include <libchiaking/chiaki_ng.hpp>

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace chiharu::detail
{

namespace lc = libchiaking;

class SavedConsoles final : public lc::consoles::ConsoleStore
{
  public:
    explicit SavedConsoles(lc::platform::RecordStore& records)
        : records(records)
    {
    }

    auto load_saved_consoles() -> lc::Expected<Saved, Error> override;
    auto save(const lc::consoles::SavedConsole& console) -> lc::Expected<void, Error> override;
    auto save(const lc::consoles::SavedPairing& pairing) -> lc::Expected<void, Error> override;
    auto remove_pairing(lc::AccountId account, lc::consoles::HardwareId console)
        -> lc::Expected<void, Error> override;
    auto remove_console(lc::consoles::HardwareId console) -> lc::Expected<void, Error> override;

  private:
    // Applies change to a copy and keeps it only once it is on the card.
    template <class Change>
    auto update(Change change) -> lc::Expected<void, Error>;
    auto loaded() -> bool;

    lc::platform::RecordStore& records;
    std::mutex mutex;
    std::optional<Saved> rows; // empty until read: never overwrite what wasn't read
};

class SavedUsers final : public lc::users::CredentialStore
{
  public:
    explicit SavedUsers(lc::platform::RecordStore& records)
        : records(records)
    {
    }

    auto load_saved_users() -> lc::Expected<std::vector<lc::users::SavedSignIn>, Error> override;
    auto load_home_users() -> lc::Expected<std::vector<lc::users::SavedHomeUser>, Error> override;
    auto save(const lc::users::SavedSignIn& user) -> lc::Expected<void, Error> override;
    auto save(const lc::users::SavedHomeUser& user) -> lc::Expected<void, Error> override;
    auto remove(lc::AccountId account) -> lc::Expected<void, Error> override;

    struct Rows
    {
        std::vector<lc::users::SavedSignIn> signIns;
        std::vector<lc::users::SavedHomeUser> homeUsers;
    };

  private:
    template <class Change>
    auto update(Change change) -> lc::Expected<void, Error>;
    auto loaded() -> bool;

    lc::platform::RecordStore& records;
    std::mutex mutex;
    std::optional<Rows> rows;
};

// The player's settings, in their own record. nullopt when the record
// exists but can't be read.
std::optional<Settings> readSettings(lc::platform::RecordStore& records);
bool writeSettings(lc::platform::RecordStore& records, const Settings& settings);

// Console addresses added by hand, in their own record; same convention.
std::optional<std::vector<std::string>> readAddresses(lc::platform::RecordStore& records);
bool writeAddresses(lc::platform::RecordStore& records, const std::vector<std::string>& addresses);

// This device's Tailscale keys, as hex: empty when not signed in. Clear
// text like the rest (see the top of this file).
struct TailscaleKeys
{
    std::string machine;
    std::string node;
};
std::optional<TailscaleKeys> readTailscale(lc::platform::RecordStore& records);
bool writeTailscale(lc::platform::RecordStore& records, const TailscaleKeys& keys);

// Datacenter measurements are a cache the core can rebuild: memory only.
class MemoryDatacenterStore final : public lc::play::DatacenterStore
{
  public:
    auto load(lc::catalog::ServiceGeneration service)
        -> lc::Expected<std::vector<lc::play::DatacenterMeasurement>, Error> override
    {
        std::scoped_lock lock(mutex);
        auto it = measurements.find(service);
        if (it == measurements.end())
            return std::vector<lc::play::DatacenterMeasurement>{};
        return it->second;
    }

    auto save(lc::catalog::ServiceGeneration service,
        std::span<const lc::play::DatacenterMeasurement> values) -> lc::Expected<void, Error> override
    {
        std::scoped_lock lock(mutex);
        measurements[service].assign(values.begin(), values.end());
        return {};
    }

  private:
    std::mutex mutex;
    std::map<lc::catalog::ServiceGeneration, std::vector<lc::play::DatacenterMeasurement>> measurements;
};

} // namespace chiharu::detail
