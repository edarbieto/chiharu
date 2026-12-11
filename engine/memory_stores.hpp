// SPDX-License-Identifier: AGPL-3.0-only
//
// Stores that keep everything in memory: enough to search and pair until
// persistence lands. Everything is lost when the app exits.

#pragma once

#include <libchiaking/chiaki_ng.hpp>

#include <algorithm>
#include <map>
#include <mutex>
#include <vector>

namespace chiharu::detail
{

namespace lc = libchiaking;

class MemoryConsoleStore final : public lc::consoles::ConsoleStore
{
  public:
    auto load_saved_consoles() -> lc::Expected<Saved, Error> override
    {
        std::scoped_lock lock(mutex);
        Saved saved{ consoles, {} };
        for (const auto& pairing : pairings)
            saved.pairings.push_back(pairing.clone());
        return saved;
    }

    auto save(const lc::consoles::SavedConsole& console) -> lc::Expected<void, Error> override
    {
        std::scoped_lock lock(mutex);
        std::erase_if(consoles, [&](const auto& c) { return c.hardware_id == console.hardware_id; });
        consoles.push_back(console);
        return {};
    }

    auto save(const lc::consoles::SavedPairing& pairing) -> lc::Expected<void, Error> override
    {
        std::scoped_lock lock(mutex);
        std::erase_if(pairings, [&](const auto& p) {
            return p.account == pairing.account && p.console == pairing.console;
        });
        pairings.push_back(pairing.clone());
        return {};
    }

    auto remove_pairing(lc::AccountId account, lc::consoles::HardwareId console)
        -> lc::Expected<void, Error> override
    {
        std::scoped_lock lock(mutex);
        std::erase_if(pairings, [&](const auto& p) { return p.account == account && p.console == console; });
        return {};
    }

    auto remove_console(lc::consoles::HardwareId console) -> lc::Expected<void, Error> override
    {
        std::scoped_lock lock(mutex);
        std::erase_if(pairings, [&](const auto& p) { return p.console == console; });
        std::erase_if(consoles, [&](const auto& c) { return c.hardware_id == console; });
        return {};
    }

  private:
    std::mutex mutex;
    std::vector<lc::consoles::SavedConsole> consoles;
    std::vector<lc::consoles::SavedPairing> pairings;
};

class MemoryCredentialStore final : public lc::users::CredentialStore
{
  public:
    auto load_saved_users() -> lc::Expected<std::vector<lc::users::SavedSignIn>, Error> override
    {
        std::scoped_lock lock(mutex);
        std::vector<lc::users::SavedSignIn> copy;
        for (const auto& user : signIns)
            copy.push_back(user.clone());
        return copy;
    }

    auto load_home_users() -> lc::Expected<std::vector<lc::users::SavedHomeUser>, Error> override
    {
        std::scoped_lock lock(mutex);
        return homeUsers;
    }

    auto save(const lc::users::SavedSignIn& user) -> lc::Expected<void, Error> override
    {
        std::scoped_lock lock(mutex);
        std::erase_if(signIns, [&](const auto& u) { return u.account == user.account; });
        signIns.push_back(user.clone());
        return {};
    }

    auto save(const lc::users::SavedHomeUser& user) -> lc::Expected<void, Error> override
    {
        std::scoped_lock lock(mutex);
        std::erase_if(homeUsers, [&](const auto& u) { return u.account == user.account; });
        homeUsers.push_back(user);
        return {};
    }

    auto remove(lc::AccountId account) -> lc::Expected<void, Error> override
    {
        std::scoped_lock lock(mutex);
        std::erase_if(signIns, [&](const auto& u) { return u.account == account; });
        std::erase_if(homeUsers, [&](const auto& u) { return u.account == account; });
        return {};
    }

  private:
    std::mutex mutex;
    std::vector<lc::users::SavedSignIn> signIns;
    std::vector<lc::users::SavedHomeUser> homeUsers;
};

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
