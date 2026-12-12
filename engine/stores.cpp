// SPDX-License-Identifier: AGPL-3.0-only
//
// Records are plain text, one row per line, "key field field ...": easy to
// inspect on the card, and every field is either a token without spaces or
// the rest of the line. "-" marks an absent optional field. Secrets only
// pass through SecretString or are wiped after parsing.

#include "stores.hpp"

#include <libchiaking/detail/secure_zero.hpp>
#include <libchiaking/platform/storage/record_store.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <string>
#include <string_view>

namespace chiharu::detail
{

namespace
{

using lc::SecretString;
using Time = std::chrono::system_clock::time_point;

constexpr std::string_view header = "chiharu 1";
constexpr std::string_view absent = "-";

const lc::platform::RecordName& consolesRecord()
{
    static const auto name = *lc::platform::RecordName::parse("chiharu/consoles");
    return name;
}

const lc::platform::RecordName& settingsRecord()
{
    static const auto name = *lc::platform::RecordName::parse("chiharu/settings");
    return name;
}

const lc::platform::RecordName& addressesRecord()
{
    static const auto name = *lc::platform::RecordName::parse("chiharu/addresses");
    return name;
}

const lc::platform::RecordName& tailscaleRecord()
{
    static const auto name = *lc::platform::RecordName::parse("chiharu/tailscale");
    return name;
}

const lc::platform::RecordName& usersRecord()
{
    static const auto name = *lc::platform::RecordName::parse("chiharu/users");
    return name;
}

// ---- writing

class Writer
{
  public:
    Writer()
    {
        text += header;
        text += '\n';
    }

    Writer& key(std::string_view key)
    {
        text += key;
        return *this;
    }

    Writer& field(std::string_view value)
    {
        text += ' ';
        text += value.empty() ? absent : value;
        return *this;
    }

    Writer& field(std::uint64_t value)
    {
        return field(std::to_string(value));
    }

    Writer& field(std::optional<Time> time)
    {
        if (!time)
            return field(absent);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(time->time_since_epoch());
        return field(std::to_string(ms.count()));
    }

    Writer& hex(std::span<const std::byte> bytes)
    {
        static constexpr char digits[] = "0123456789abcdef";
        text += ' ';
        for (auto byte : bytes)
        {
            text += digits[std::to_integer<unsigned>(byte) >> 4];
            text += digits[std::to_integer<unsigned>(byte) & 0xf];
        }
        return *this;
    }

    // The rest of the line, spaces allowed: only valid as the last field.
    Writer& rest(std::string_view value)
    {
        text += ' ';
        text += value;
        return *this;
    }

    void end()
    {
        text += '\n';
    }

    std::span<const std::byte> bytes() const
    {
        return text.bytes();
    }

  private:
    SecretString text;
};

// ---- reading

class Fields
{
  public:
    explicit Fields(std::string_view line)
        : line(line)
    {
    }

    std::optional<std::string_view> next()
    {
        if (line.empty())
            return std::nullopt;
        auto space = line.find(' ');
        auto field = line.substr(0, space);
        line       = space == std::string_view::npos ? std::string_view{} : line.substr(space + 1);
        return field;
    }

    // An optional text field: "-" or nothing reads as empty.
    std::string_view text()
    {
        auto field = next();
        return !field || *field == absent ? std::string_view{} : *field;
    }

    std::string_view rest() const
    {
        return line;
    }

    template <class Int>
    std::optional<Int> number()
    {
        auto field = next();
        Int value{};
        if (!field || std::from_chars(field->data(), field->data() + field->size(), value).ec != std::errc{})
            return std::nullopt;
        return value;
    }

    // nullopt: malformed. Inner nullopt: written as absent.
    std::optional<std::optional<Time>> time()
    {
        auto field = next();
        if (!field)
            return std::nullopt;
        if (*field == absent)
            return std::optional<Time>{};
        std::int64_t ms{};
        if (std::from_chars(field->data(), field->data() + field->size(), ms).ec != std::errc{})
            return std::nullopt;
        return std::optional<Time>{ Time{ std::chrono::duration_cast<Time::duration>(std::chrono::milliseconds{ ms }) } };
    }

    template <std::size_t N>
    bool hex(std::array<std::byte, N>& out)
    {
        auto field = next();
        if (!field || field->size() != N * 2)
            return false;
        for (std::size_t i = 0; i < N; ++i)
        {
            unsigned value{};
            auto pair = field->substr(i * 2, 2);
            if (std::from_chars(pair.data(), pair.data() + 2, value, 16).ec != std::errc{})
                return false;
            out[i] = static_cast<std::byte>(value);
        }
        return true;
    }

  private:
    std::string_view line;
};

// Calls row(key, fields) for each line after the header. False if the
// header is wrong or any row is rejected.
template <class Row>
bool forEachRow(std::string_view text, Row row)
{
    bool first = true;
    while (!text.empty())
    {
        auto newline = text.find('\n');
        auto line    = text.substr(0, newline);
        text         = newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1);
        if (first)
        {
            if (line != header)
                return false;
            first = false;
            continue;
        }
        if (line.empty())
            continue;
        Fields fields(line);
        auto key = fields.next();
        if (!key || !row(*key, fields))
            return false;
    }
    return !first;
}

// Reads a record and wipes the bytes once parsed. not_found is an empty
// store; any other failure, or a record that doesn't parse, is nullopt.
template <class Rows, class Parse>
std::optional<Rows> readRecord(lc::platform::RecordStore& records, const lc::platform::RecordName& name, Parse parse)
{
    auto record = records.read(name);
    if (!record)
    {
        if (record.error() == lc::platform::StorageError::not_found)
            return Rows{};
        return std::nullopt;
    }
    auto& data = record->data;
    auto rows  = parse(std::string_view{ reinterpret_cast<const char*>(data.data()), data.size() });
    lc::memory::secure_zero(std::span{ data });
    return rows;
}

// ---- consoles

using lc::consoles::ConsoleStore;
using lc::consoles::SavedConsole;
using lc::consoles::SavedPairing;

ConsoleStore::Saved copy(const ConsoleStore::Saved& saved)
{
    ConsoleStore::Saved result{ saved.consoles, {} };
    for (const auto& pairing : saved.pairings)
        result.pairings.push_back(pairing.clone());
    return result;
}

Writer encode(const ConsoleStore::Saved& saved)
{
    Writer out;
    // Firmware comes before the address: the address is checked against
    // the firmware's generation when it is read back.
    for (const auto& console : saved.consoles)
    {
        out.key("console").field(console.hardware_id.text()).end();
        out.key("firmware").field(static_cast<std::uint64_t>(console.firmware.family())).end();
        out.key("name").field(static_cast<std::uint64_t>(console.name.source())).rest(console.name.text()).end();
        if (console.last_address)
            out.key("address").field(console.last_address->text()).end();
    }
    for (const auto& pairing : saved.pairings)
    {
        out.key("pairing")
            .field(pairing.account.value())
            .field(pairing.console.text())
            .field(pairing.keys.key_type())
            .hex(pairing.keys.registration_key())
            .hex(pairing.keys.remote_play_key())
            .field(pairing.device_uid ? pairing.device_uid->text() : std::string{})
            .end();
    }
    return out;
}

std::optional<ConsoleStore::Saved> decodeConsoles(std::string_view text)
{
    using namespace lc::consoles;
    ConsoleStore::Saved saved;
    bool ok = forEachRow(text, [&](std::string_view key, Fields& fields) {
        if (key == "console")
        {
            auto id = HardwareId::parse(fields.text());
            if (!id)
                return false;
            saved.consoles.push_back({ *id, Firmware::newest(lc::consoles::Generation::ps5), ConsoleName::of(lc::consoles::Generation::ps5) });
            return true;
        }
        if (key == "pairing")
        {
            auto account = fields.number<std::uint64_t>();
            auto console = HardwareId::parse(fields.text());
            auto type    = fields.number<std::uint32_t>();
            std::array<std::byte, PairingKeys::registration_key_size> registration{};
            std::array<std::byte, PairingKeys::remote_play_key_size> remotePlay{};
            bool hexOk = fields.hex(registration) && fields.hex(remotePlay);
            auto keys  = hexOk && type ? PairingKeys::create(registration, remotePlay, *type) : std::nullopt;
            lc::memory::secure_zero(std::span{ registration });
            lc::memory::secure_zero(std::span{ remotePlay });
            if (!account || !console || !keys)
                return false;
            std::optional<DeviceUid> uid;
            if (auto uidText = fields.text(); !uidText.empty())
            {
                uid = DeviceUid::parse(uidText);
                if (!uid)
                    return false;
            }
            saved.pairings.push_back({ lc::AccountId{ *account }, *console, std::move(*keys), uid });
            return true;
        }

        // The rest describe the console row above them.
        if (saved.consoles.empty())
            return false;
        auto& console = saved.consoles.back();
        if (key == "firmware")
        {
            auto family = fields.number<unsigned>();
            if (!family || *family > static_cast<unsigned>(Firmware::Family::ps5_1))
                return false;
            console.firmware = Firmware{ static_cast<Firmware::Family>(*family) };
            return true;
        }
        if (key == "name")
        {
            auto source = fields.number<unsigned>();
            if (!source || *source > static_cast<unsigned>(ConsoleName::Source::renamed))
                return false;
            auto name = ConsoleName::create(std::string{ fields.rest() }, static_cast<ConsoleName::Source>(*source));
            if (!name)
                return false;
            console.name = std::move(*name);
            return true;
        }
        if (key == "address")
        {
            auto host = Host::create(fields.text(), console.firmware.generation());
            if (!host)
                return false;
            console.last_address = std::move(*host);
            return true;
        }
        return false;
    });
    if (!ok)
        return std::nullopt;
    return saved;
}

// ---- users

using lc::users::SavedHomeUser;
using lc::users::SavedSignIn;

SavedUsers::Rows copy(const SavedUsers::Rows& rows)
{
    SavedUsers::Rows result{ {}, rows.homeUsers };
    for (const auto& user : rows.signIns)
        result.signIns.push_back(user.clone());
    return result;
}

Writer encode(const SavedUsers::Rows& rows)
{
    Writer out;
    for (const auto& user : rows.signIns)
    {
        out.key("user").field(user.account.value()).field(user.npsso.view()).field(user.online_id).end();
        if (user.store)
            out.key("store").field(user.store->token.view()).field(user.store->expires_at).field(user.store->obtained_at).end();
        if (user.store_refresh)
            out.key("store_refresh")
                .field(user.store_refresh->token.view())
                .field(user.store_refresh->obtained_at)
                .field(user.store_refresh->expires_at)
                .end();
        if (user.remote_play)
            out.key("remote_play")
                .field(user.remote_play->token.view())
                .field(user.remote_play->expires_at)
                .field(user.remote_play->obtained_at)
                .end();
        if (user.remote_play_refresh)
            out.key("remote_play_refresh")
                .field(user.remote_play_refresh->token.view())
                .field(user.remote_play_refresh->obtained_at)
                .field(user.remote_play_refresh->expires_at)
                .end();
        if (user.region)
            out.key("region").field(user.region->country).field(user.region->language).end();

        const auto& context = user.context;
        auto age            = context.age() ? std::to_string(*context.age()) : std::string{};
        auto child          = context.is_child() ? std::string{ *context.is_child() ? "1" : "0" } : std::string{};
        out.key("context")
            .field(context.legal_country().value_or(""))
            .field(context.locale().value_or(""))
            .field(age)
            .field(child)
            .field(context.issued_at())
            .end();

        if (user.device)
            out.key("device").field(user.device->view()).end();
        out.key("npsso_times").field(user.npsso_obtained_at).field(user.npsso_expires_at).end();
    }
    for (const auto& user : rows.homeUsers)
        out.key("home").field(user.account.value()).rest(user.name).end();
    return out;
}

std::optional<SavedUsers::Rows> decodeUsers(std::string_view text)
{
    using namespace lc::users;
    SavedUsers::Rows rows;
    bool ok = forEachRow(text, [&](std::string_view key, Fields& fields) {
        if (key == "user")
        {
            auto account = fields.number<std::uint64_t>();
            auto npsso   = fields.text();
            if (!account)
                return false;
            rows.signIns.push_back({ lc::AccountId{ *account }, std::string{ fields.text() }, Npsso{ npsso } });
            return true;
        }
        if (key == "home")
        {
            auto account = fields.number<std::uint64_t>();
            if (!account)
                return false;
            rows.homeUsers.push_back({ lc::AccountId{ *account }, std::string{ fields.rest() } });
            return true;
        }

        if (rows.signIns.empty())
            return false;
        auto& user = rows.signIns.back();
        if (key == "store" || key == "remote_play")
        {
            auto token    = fields.text();
            auto expires  = fields.time();
            auto obtained = fields.time();
            if (!expires || !*expires || !obtained)
                return false;
            if (key == "store")
                user.store.emplace(AppToken{ token }, **expires, *obtained);
            else
                user.remote_play.emplace(BearerToken{ token }, **expires, *obtained);
            return true;
        }
        if (key == "store_refresh" || key == "remote_play_refresh")
        {
            auto token    = fields.text();
            auto obtained = fields.time();
            auto expires  = fields.time();
            if (!obtained || !expires)
                return false;
            if (key == "store_refresh")
                user.store_refresh.emplace(AppRefreshToken{ token }, *obtained, *expires);
            else
                user.remote_play_refresh.emplace(RemotePlayRefreshToken{ token }, *obtained, *expires);
            return true;
        }
        if (key == "region")
        {
            auto country = fields.text();
            user.region  = Region{ std::string{ country }, std::string{ fields.text() } };
            return true;
        }
        if (key == "context")
        {
            AccountContext::Stated stated;
            if (auto country = fields.text(); !country.empty())
                stated.legal_country = std::string{ country };
            if (auto locale = fields.text(); !locale.empty())
                stated.locale = std::string{ locale };
            if (auto age = fields.text(); !age.empty())
            {
                std::int64_t value{};
                if (std::from_chars(age.data(), age.data() + age.size(), value).ec != std::errc{})
                    return false;
                stated.age = value;
            }
            if (auto child = fields.text(); !child.empty())
                stated.is_child = child == "1";
            auto issued = fields.time();
            if (!issued)
                return false;
            stated.issued_at = *issued;
            user.context     = AccountContext::stating(stated);
            return true;
        }
        if (key == "device")
        {
            auto device = DeviceId::parse(fields.text());
            if (!device)
                return false;
            user.device.emplace(std::move(*device));
            return true;
        }
        if (key == "npsso_times")
        {
            auto obtained = fields.time();
            auto expires  = fields.time();
            if (!obtained || !expires)
                return false;
            user.npsso_obtained_at = *obtained;
            user.npsso_expires_at  = *expires;
            return true;
        }
        return false;
    });
    if (!ok)
        return std::nullopt;
    return rows;
}

} // namespace

// ---- SavedConsoles

bool SavedConsoles::loaded()
{
    if (!rows)
        rows = readRecord<Saved>(records, consolesRecord(), decodeConsoles);
    return rows.has_value();
}

template <class Change>
auto SavedConsoles::update(Change change) -> lc::Expected<void, Error>
{
    std::scoped_lock lock(mutex);
    if (!loaded())
        return lc::unexpected(Error::unavailable);
    auto next = copy(*rows);
    change(next);
    if (!records.write_atomic(consolesRecord(), encode(next).bytes()))
        return lc::unexpected(Error::unavailable);
    rows = std::move(next);
    return {};
}

auto SavedConsoles::load_saved_consoles() -> lc::Expected<Saved, Error>
{
    std::scoped_lock lock(mutex);
    if (!loaded())
        return lc::unexpected(Error::unavailable);
    return copy(*rows);
}

auto SavedConsoles::save(const SavedConsole& console) -> lc::Expected<void, Error>
{
    return update([&](Saved& saved) {
        std::erase_if(saved.consoles, [&](const auto& c) { return c.hardware_id == console.hardware_id; });
        saved.consoles.push_back(console);
    });
}

auto SavedConsoles::save(const SavedPairing& pairing) -> lc::Expected<void, Error>
{
    return update([&](Saved& saved) {
        std::erase_if(saved.pairings,
            [&](const auto& p) { return p.account == pairing.account && p.console == pairing.console; });
        saved.pairings.push_back(pairing.clone());
    });
}

auto SavedConsoles::remove_pairing(lc::AccountId account, lc::consoles::HardwareId console)
    -> lc::Expected<void, Error>
{
    return update([&](Saved& saved) {
        std::erase_if(saved.pairings, [&](const auto& p) { return p.account == account && p.console == console; });
    });
}

auto SavedConsoles::remove_console(lc::consoles::HardwareId console) -> lc::Expected<void, Error>
{
    return update([&](Saved& saved) {
        std::erase_if(saved.pairings, [&](const auto& p) { return p.console == console; });
        std::erase_if(saved.consoles, [&](const auto& c) { return c.hardware_id == console; });
    });
}

// ---- SavedUsers

bool SavedUsers::loaded()
{
    if (!rows)
        rows = readRecord<Rows>(records, usersRecord(), decodeUsers);
    return rows.has_value();
}

template <class Change>
auto SavedUsers::update(Change change) -> lc::Expected<void, Error>
{
    std::scoped_lock lock(mutex);
    if (!loaded())
        return lc::unexpected(Error::unavailable);
    auto next = copy(*rows);
    change(next);
    if (!records.write_atomic(usersRecord(), encode(next).bytes()))
        return lc::unexpected(Error::unavailable);
    rows = std::move(next);
    return {};
}

auto SavedUsers::load_saved_users() -> lc::Expected<std::vector<SavedSignIn>, Error>
{
    std::scoped_lock lock(mutex);
    if (!loaded())
        return lc::unexpected(Error::unavailable);
    return std::move(copy(*rows).signIns);
}

auto SavedUsers::load_home_users() -> lc::Expected<std::vector<SavedHomeUser>, Error>
{
    std::scoped_lock lock(mutex);
    if (!loaded())
        return lc::unexpected(Error::unavailable);
    return rows->homeUsers;
}

auto SavedUsers::save(const SavedSignIn& user) -> lc::Expected<void, Error>
{
    return update([&](Rows& next) {
        std::erase_if(next.signIns, [&](const auto& u) { return u.account == user.account; });
        next.signIns.push_back(user.clone());
    });
}

auto SavedUsers::save(const SavedHomeUser& user) -> lc::Expected<void, Error>
{
    return update([&](Rows& next) {
        std::erase_if(next.homeUsers, [&](const auto& u) { return u.account == user.account; });
        next.homeUsers.push_back(user);
    });
}

auto SavedUsers::remove(lc::AccountId account) -> lc::Expected<void, Error>
{
    return update([&](Rows& next) {
        std::erase_if(next.signIns, [&](const auto& u) { return u.account == account; });
        std::erase_if(next.homeUsers, [&](const auto& u) { return u.account == account; });
    });
}

// ---- settings

// Unknown keys are skipped, so a newer file still loads; a bad value keeps
// the default.
std::optional<Settings> readSettings(lc::platform::RecordStore& records)
{
    return readRecord<Settings>(records, settingsRecord(), [](std::string_view text) -> std::optional<Settings> {
        Settings settings;
        bool read = forEachRow(text, [&](std::string_view key, Fields& fields) {
            if (key == "height")
                settings.height = fields.number<std::uint32_t>().value_or(settings.height);
            else if (key == "fps")
                settings.fps = fields.number<std::uint32_t>().value_or(settings.fps);
            else if (key == "bitrate")
                settings.bitrate_kbps = fields.number<std::uint32_t>().value_or(settings.bitrate_kbps);
            else if (key == "away_height")
                settings.away_height = fields.number<std::uint32_t>().value_or(settings.away_height);
            else if (key == "away_bitrate")
                settings.away_bitrate_kbps = fields.number<std::uint32_t>().value_or(settings.away_bitrate_kbps);
            else if (key == "codec")
                settings.hevc = fields.text() == "h265";
            else if (key == "swap_buttons")
                settings.swap_buttons = fields.number<int>().value_or(0) != 0;
            else if (key == "frame_pacing")
                settings.frame_pacing = fields.number<int>().value_or(1) != 0;
            else if (key == "show_stats")
                settings.show_stats = fields.number<int>().value_or(0) != 0;
            else if (key == "vibration_level")
                settings.vibration = std::min(fields.number<std::uint32_t>().value_or(settings.vibration), 3u);
            return true;
        });
        return read ? std::optional(settings) : std::nullopt;
    });
}

bool writeSettings(lc::platform::RecordStore& records, const Settings& settings)
{
    Writer out;
    out.key("height").field(settings.height).end();
    out.key("fps").field(settings.fps).end();
    out.key("bitrate").field(settings.bitrate_kbps).end();
    out.key("away_height").field(settings.away_height).end();
    out.key("away_bitrate").field(settings.away_bitrate_kbps).end();
    out.key("codec").field(settings.hevc ? "h265" : "h264").end();
    out.key("swap_buttons").field(settings.swap_buttons ? 1 : 0).end();
    out.key("vibration_level").field(settings.vibration).end();
    out.key("show_stats").field(settings.show_stats ? 1 : 0).end();
    out.key("frame_pacing").field(settings.frame_pacing ? 1 : 0).end();
    return records.write_atomic(settingsRecord(), out.bytes()).has_value();
}

// ---- addresses

std::optional<std::vector<std::string>> readAddresses(lc::platform::RecordStore& records)
{
    using Addresses = std::vector<std::string>;
    return readRecord<Addresses>(records, addressesRecord(), [](std::string_view text) -> std::optional<Addresses> {
        Addresses addresses;
        bool read = forEachRow(text, [&](std::string_view key, Fields& fields) {
            if (key == "address")
                if (auto address = fields.text(); !address.empty())
                    addresses.emplace_back(address);
            return true;
        });
        return read ? std::optional(addresses) : std::nullopt;
    });
}

bool writeAddresses(lc::platform::RecordStore& records, const std::vector<std::string>& addresses)
{
    Writer out;
    for (const auto& address : addresses)
        out.key("address").field(address).end();
    return records.write_atomic(addressesRecord(), out.bytes()).has_value();
}

std::optional<TailscaleKeys> readTailscale(lc::platform::RecordStore& records)
{
    return readRecord<TailscaleKeys>(records, tailscaleRecord(), [](std::string_view text) -> std::optional<TailscaleKeys> {
        TailscaleKeys keys;
        bool read = forEachRow(text, [&](std::string_view key, Fields& fields) {
            if (key == "machine")
                keys.machine = fields.text();
            else if (key == "node")
                keys.node = fields.text();
            return true;
        });
        return read ? std::optional(keys) : std::nullopt;
    });
}

bool writeTailscale(lc::platform::RecordStore& records, const TailscaleKeys& keys)
{
    Writer out;
    if (!keys.node.empty())
    {
        out.key("machine").field(keys.machine).end();
        out.key("node").field(keys.node).end();
    }
    return records.write_atomic(tailscaleRecord(), out.bytes()).has_value();
}

} // namespace chiharu::detail
