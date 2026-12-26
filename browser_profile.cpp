#include "browser_profile.h"

#include <SQLiteCpp/SQLiteCpp.h>
#include <sqlite3.h>
#include <nlohmann/json.hpp>

#ifdef HAVE_OPENSSL
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <openssl/hmac.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_set>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace fs = std::filesystem;

namespace {

bool isRegularFile(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec) && !ec;
}

bool isDirectory(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec) && !ec;
}

std::string trim(std::string s) {
    auto first = std::find_if_not(s.begin(), s.end(),
        [](unsigned char c) { return std::isspace(c); });
    auto last  = std::find_if_not(s.rbegin(), s.rend(),
        [](unsigned char c) { return std::isspace(c); }).base();
    if (first >= last) return {};
    return std::string(first, last);
}

std::string pathKey(const fs::path& p) {
    std::error_code ec;
    fs::path n = fs::weakly_canonical(p, ec);
    if (ec) n = p.lexically_normal();
    std::string key = n.u8string();
#ifdef _WIN32
    std::transform(key.begin(), key.end(), key.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
    return key;
}

std::chrono::system_clock::time_point fromFirefoxTime(std::int64_t v) {
    if (v <= 0) return {};
    return std::chrono::system_clock::time_point{std::chrono::microseconds{v}};
}

class TempFile {
public:
    explicit TempFile(fs::path p) : path_(std::move(p)) {}
    ~TempFile() {
        std::error_code ec;
        fs::remove(path_, ec);
        fs::remove(fs::path(path_.u8string() + "-wal"), ec);
        fs::remove(fs::path(path_.u8string() + "-shm"), ec);
    }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    const fs::path& path() const { return path_; }
private:
    fs::path path_;
};

bool copyIfExists(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    if (!fs::is_regular_file(src, ec) || ec) return false;
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    return !ec;
}

std::unique_ptr<TempFile> copyToTemp(const fs::path& src) {
    static std::atomic<std::uint64_t> counter{0};
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::ostringstream name;
    name << "histview_" << stamp << "_" << counter.fetch_add(1) << ".sqlite";
    auto dst = fs::temp_directory_path() / name.str();
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing);
    copyIfExists(fs::path(src.u8string() + "-wal"), fs::path(dst.u8string() + "-wal"));
    copyIfExists(fs::path(src.u8string() + "-shm"), fs::path(dst.u8string() + "-shm"));
    return std::make_unique<TempFile>(dst);
}

// --- Регистронезависимый UTF-8 поиск --------------------------------------

std::u32string utf8Decode(const std::string& s) {
    std::u32string out;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        char32_t cp = 0;
        int len = 0;
        if (c < 0x80)          { cp = c;        len = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
        else { ++i; continue; }

        if (i + static_cast<std::size_t>(len) > s.size()) break;
        bool ok = true;
        for (int k = 1; k < len; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + static_cast<std::size_t>(k)]);
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { ++i; continue; }
        out.push_back(cp);
        i += static_cast<std::size_t>(len);
    }
    return out;
}

void utf8Append(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

char32_t toLowerCodepoint(char32_t cp) {
    if (cp >= U'A' && cp <= U'Z') return cp + 0x20;
    if (cp >= 0x00C0 && cp <= 0x00DE && cp != 0x00D7) return cp + 0x20;
    if (cp >= 0x0400 && cp <= 0x040F) return cp + 0x50;
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 0x20;
    return cp;
}

std::string toLowerUtf8(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char32_t cp : utf8Decode(s)) utf8Append(out, toLowerCodepoint(cp));
    return out;
}

void sqlLowerU8(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    if (argc != 1 || sqlite3_value_type(argv[0]) == SQLITE_NULL) {
        sqlite3_result_null(ctx);
        return;
    }
    const auto* text = reinterpret_cast<const char*>(sqlite3_value_text(argv[0]));
    const auto bytes = static_cast<std::size_t>(sqlite3_value_bytes(argv[0]));
    const std::string lowered = toLowerUtf8(std::string(text ? text : "", text ? bytes : 0));
    sqlite3_result_text(ctx, lowered.c_str(), static_cast<int>(lowered.size()), SQLITE_TRANSIENT);
}

void registerLowerU8(SQLite::Database& db) {
    sqlite3_create_function_v2(
        db.getHandle(), "lower_u8", 1,
        SQLITE_UTF8 | SQLITE_DETERMINISTIC,
        nullptr, &sqlLowerU8, nullptr, nullptr, nullptr);
}

// --- Открытие places.sqlite ------------------------------------------------

std::unique_ptr<SQLite::Database>
openDatabase(const fs::path& dbFile, std::unique_ptr<TempFile>& cleanup) {
    try {
        cleanup = copyToTemp(dbFile);
        auto db = std::make_unique<SQLite::Database>(
            cleanup->path().u8string(), SQLite::OPEN_READONLY);
        db->exec("PRAGMA busy_timeout = 3000;");
        registerLowerU8(*db);
        return db;
    } catch (const std::exception&) {
        cleanup.reset();
    }

    auto db = std::make_unique<SQLite::Database>(
        dbFile.u8string(), SQLite::OPEN_READONLY);
    db->exec("PRAGMA busy_timeout = 3000;");
    registerLowerU8(*db);
    return db;
}

} // namespace

// ==========================================================================
//  Дополнение: экспорт cookies и сохранённых паролей
// ==========================================================================

namespace {

std::string fmtTimeLocal(std::chrono::system_clock::time_point tp) {
    if (tp == std::chrono::system_clock::time_point{}) return "";
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

std::vector<uint8_t> readBlobColumn(SQLite::Statement& q, int col) {
    const void* p = q.getColumn(col).getBlob();
    int n = q.getColumn(col).getBytes();
    if (!p || n <= 0) return {};
    const auto* b = static_cast<const uint8_t*>(p);
    return std::vector<uint8_t>(b, b + n);
}

#ifdef HAVE_OPENSSL

std::vector<uint8_t> base64Decode(const std::string& s) {
    std::vector<uint8_t> out;
    out.reserve(s.size() * 3 / 4);
    int val = 0, valb = -8;
    for (unsigned char c : s) {
        if (c == '=') break;
        int d;
        if      (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+') d = 62;
        else if (c == '/') d = 63;
        else continue;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

std::vector<uint8_t> pkcs7Unpad(const std::vector<uint8_t>& in) {
    if (in.empty()) return in;
    uint8_t pad = in.back();
    if (pad == 0 || pad > 16 || pad > in.size()) return in;
    for (size_t i = in.size() - pad; i < in.size(); ++i)
        if (in[i] != pad) return in;
    return std::vector<uint8_t>(in.begin(), in.end() - pad);
}

std::vector<uint8_t> aes256CbcDecrypt(
    const std::vector<uint8_t>& key,
    const std::vector<uint8_t>& iv,
    const std::vector<uint8_t>& ct) {
    if (key.size() != 32) throw std::runtime_error("AES key must be 32 bytes");
    if (iv.size()  != 16) throw std::runtime_error("AES IV must be 16 bytes");

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) throw std::runtime_error("EVP_CIPHER_CTX_new failed");

    std::vector<uint8_t> pt(ct.size() + 16);
    int len = 0, total = 0;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_cbc(), nullptr,
                                 key.data(), iv.data()) == 1
           && EVP_DecryptUpdate(ctx, pt.data(), &len,
                                ct.data(), (int)ct.size()) == 1;
    total = len;
    ok = ok && EVP_DecryptFinal_ex(ctx, pt.data() + total, &len) == 1;
    total += len;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) throw std::runtime_error("AES decrypt failed");
    pt.resize(total);
    return pt;
}

std::vector<uint8_t> pbkdf2Sha256(
    const std::string& password,
    const std::vector<uint8_t>& salt,
    uint32_t iterations,
    size_t outLen) {
    std::vector<uint8_t> out(outLen);
    if (PKCS5_PBKDF2_HMAC(password.data(), (int)password.size(),
                          salt.data(), (int)salt.size(),
                          (int)iterations, EVP_sha256(),
                          (int)outLen, out.data()) != 1)
        throw std::runtime_error("PBKDF2 failed");
    return out;
}

std::vector<uint8_t> decryptPbeKey(const std::vector<uint8_t>& globalSalt,
                                   const std::vector<uint8_t>& pbe) {
    if (pbe.size() < 8) throw std::runtime_error("PBE blob too short");
    uint8_t version = pbe[0];
    if (version != 0x01 && version != 0x02)
        throw std::runtime_error("Unsupported PBE version");

    uint32_t iter = uint32_t(pbe[1]) | (uint32_t(pbe[2]) << 8) |
                    (uint32_t(pbe[3]) << 16) | (uint32_t(pbe[4]) << 24);
    size_t pos = 5;
    if (pos >= pbe.size()) throw std::runtime_error("PBE truncated (salt_len)");
    uint8_t saltLen = pbe[pos++];
    if (pos + saltLen > pbe.size()) throw std::runtime_error("PBE truncated (salt)");
    std::vector<uint8_t> entrySalt(pbe.begin() + pos, pbe.begin() + pos + saltLen);
    pos += saltLen;
    if (pos >= pbe.size()) throw std::runtime_error("PBE truncated (iv_len)");
    uint8_t ivLen = pbe[pos++];
    if (pos + ivLen > pbe.size()) throw std::runtime_error("PBE truncated (iv)");
    std::vector<uint8_t> iv(pbe.begin() + pos, pbe.begin() + pos + ivLen);
    pos += ivLen;

    std::vector<uint8_t> ct(pbe.begin() + pos, pbe.end());

    std::vector<uint8_t> pbSalt = globalSalt;
    pbSalt.insert(pbSalt.end(), entrySalt.begin(), entrySalt.end());

    auto key = pbkdf2Sha256("", pbSalt, iter, 32);
    auto pt  = aes256CbcDecrypt(key, iv, ct);
    return pkcs7Unpad(pt);
}

std::vector<uint8_t> extractMasterKey(const fs::path& key4Db) {
    std::unique_ptr<TempFile> cleanup;
    auto db = openDatabase(key4Db, cleanup);

    std::vector<uint8_t> globalSalt;
    {
        SQLite::Statement q(*db,
            "SELECT item1 FROM metadata WHERE id = 'password'");
        if (!q.executeStep())
            throw std::runtime_error("key4.db: нет metadata.password");
        globalSalt = readBlobColumn(q, 0);
    }
    if (globalSalt.empty())
        throw std::runtime_error("key4.db: пустой globalSalt");

    std::vector<uint8_t> a11;
    {
        SQLite::Statement q(*db,
            "SELECT a11 FROM nssPrivate WHERE a11 IS NOT NULL LIMIT 1");
        if (!q.executeStep())
            throw std::runtime_error("key4.db: нет nssPrivate.a11");
        a11 = readBlobColumn(q, 0);
    }
    if (a11.empty())
        throw std::runtime_error("key4.db: пустой a11");

    return decryptPbeKey(globalSalt, a11);
}

std::pair<std::string, std::string> decryptLogin(
    const std::string& encryptedBase64,
    const std::vector<uint8_t>& masterKey) {
    auto blob = base64Decode(encryptedBase64);
    if (blob.size() < 3 + 16 + 32)
        throw std::runtime_error("login blob слишком короткий");

    size_t off = 0;
    if (blob[0] == 'v' && blob[1] == '1' && (blob[2] == '0' || blob[2] == '1'))
        off = 3;
    else
        throw std::runtime_error("неизвестный формат login (нет v10/v11)");

    std::vector<uint8_t> iv(blob.begin() + off, blob.begin() + off + 16);
    std::vector<uint8_t> ct(blob.begin() + off + 16, blob.end() - 32);

    auto pt = pkcs7Unpad(aes256CbcDecrypt(masterKey, iv, ct));
    if (pt.empty()) throw std::runtime_error("пустой plaintext login");

    auto nul1 = std::find(pt.begin(), pt.end(), uint8_t(0));
    if (nul1 == pt.end())
        throw std::runtime_error("в plaintext нет разделителя");

    std::string user(pt.begin(), nul1);
    auto p2 = nul1 + 1;
    auto nul2 = std::find(p2, pt.end(), uint8_t(0));
    std::string pass(p2, nul2 == pt.end() ? pt.end() : nul2);
    return {user, pass};
}

#endif // HAVE_OPENSSL

} // namespace

// ---------------------- FirefoxProfile::readHistory ------------------------

std::vector<HistoryEntry>
FirefoxProfile::readHistory(int days, const std::string& searchText) const {
    const fs::path dbFile = profilePath_ / "places.sqlite";
    if (!isRegularFile(dbFile)) {
        throw std::runtime_error("Не найден файл places.sqlite в " + profilePath_.u8string());
    }

    std::unique_ptr<TempFile> cleanup;
    auto db = openDatabase(dbFile, cleanup);

    std::string sql =
        "SELECT p.url, COALESCE(p.title, ''), COUNT(v.id), MAX(v.visit_date) "
        "FROM moz_places AS p JOIN moz_historyvisits AS v ON v.place_id = p.id "
        "WHERE v.visit_date > 0 ";
    if (days > 0) sql += "AND v.visit_date >= ? ";
    if (!searchText.empty())
        sql += "AND (instr(lower_u8(p.url), lower_u8(?)) > 0 "
               "OR instr(lower_u8(COALESCE(p.title, '')), lower_u8(?)) > 0) ";
    sql += "GROUP BY p.id ORDER BY COUNT(v.id) DESC;";

    SQLite::Statement q(*db, sql);
    int i = 1;
    if (days > 0) {
        auto cutoff = std::chrono::system_clock::now() -
                      std::chrono::hours{24LL * days};
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                      cutoff.time_since_epoch()).count();
        q.bind(i++, static_cast<std::int64_t>(us));
    }
    if (!searchText.empty()) {
        q.bind(i++, searchText);
        q.bind(i++, searchText);
    }

    std::vector<HistoryEntry> out;
    while (q.executeStep()) {
        HistoryEntry e;
        e.url         = q.getColumn(0).getString();
        e.title       = q.getColumn(1).getString();
        e.visit_count = q.getColumn(2).getInt64();
        e.last_visit  = fromFirefoxTime(q.getColumn(3).getInt64());
        out.push_back(std::move(e));
    }
    return out;
}

// ---------------------- FirefoxProfile::exportCookies ----------------------

void FirefoxProfile::exportCookies(std::ostream& out) const {
    const fs::path dbFile = profilePath_ / "cookies.sqlite";
    out << "\n# Cookies from Firefox profile: " << profileName() << "\n";
    out << "# Path: " << profilePath_.u8string() << "\n";

    if (!isRegularFile(dbFile)) {
        out << "# Файл cookies.sqlite отсутствует — cookies не найдены.\n";
        return;
    }

    std::unique_ptr<TempFile> cleanup;
    auto db = openDatabase(dbFile, cleanup);

    SQLite::Statement q(*db,
        "SELECT COALESCE(host,''), "
        "       COALESCE(name,''), "
        "       COALESCE(value,''), "
        "       COALESCE(path,'/'), "
        "       COALESCE(expiry,0), "
        "       COALESCE(isSecure,0), "
        "       COALESCE(isHttpOnly,0) "
        "FROM moz_cookies ORDER BY host, name;");

    out << "# Format: domain<TAB>path<TAB>name<TAB>value<TAB>expires<TAB>secure<TAB>httponly\n";
    out << "# (совместимо с Netscape cookie-форматом — можно скормить curl/wget)\n\n";

    size_t count = 0;
    while (q.executeStep()) {
        std::string host   = q.getColumn(0).getString();
        std::string name   = q.getColumn(1).getString();
        std::string value  = q.getColumn(2).getString();
        std::string path   = q.getColumn(3).getString();
        std::int64_t expiry = q.getColumn(4).getInt64();
        bool secure    = q.getColumn(5).getInt() != 0;
        bool httpOnly  = q.getColumn(6).getInt() != 0;

        std::string expiresStr;
        if (expiry > 0) {
            auto tp = std::chrono::system_clock::time_point{
                std::chrono::seconds{expiry}};
            expiresStr = fmtTimeLocal(tp);
        }

        out << host << '\t'
            << path << '\t'
            << name << '\t'
            << value << '\t'
            << expiresStr << '\t'
            << (secure   ? "yes" : "no") << '\t'
            << (httpOnly ? "yes" : "no") << '\n';
        ++count;
    }
    out << "\n# Всего cookies: " << count << "\n";
}

// ---------------------- FirefoxProfile::exportPasswords --------------------

void FirefoxProfile::exportPasswords(std::ostream& out) const {
    const fs::path loginsFile = profilePath_ / "logins.json";
    out << "\n# Passwords from Firefox profile: " << profileName() << "\n";
    out << "# Path: " << profilePath_.u8string() << "\n";

    if (!isRegularFile(loginsFile)) {
        out << "# Файл logins.json отсутствует — сохранённых паролей нет.\n";
        return;
    }

    std::ifstream jf(loginsFile, std::ios::binary);
    if (!jf) {
        out << "# Не удалось открыть logins.json.\n";
        return;
    }

    nlohmann::json j;
    try { jf >> j; }
    catch (const std::exception& e) {
        out << "# Ошибка разбора logins.json: " << e.what() << "\n";
        return;
    }

    if (!j.contains("logins") || !j["logins"].is_array()) {
        out << "# В logins.json нет массива \"logins\".\n";
        return;
    }

    std::vector<uint8_t> masterKey;
    bool canDecrypt = false;
#ifdef HAVE_OPENSSL
    const fs::path key4 = profilePath_ / "key4.db";
    if (isRegularFile(key4)) {
        try {
            masterKey = extractMasterKey(key4);
            canDecrypt = masterKey.size() == 32;
            if (!canDecrypt)
                out << "# Мастер-ключ получен, но имеет неожиданный размер.\n";
        } catch (const std::exception& e) {
            out << "# Не удалось извлечь мастер-ключ: " << e.what() << "\n";
        }
    } else {
        out << "# Файл key4.db отсутствует.\n";
    }
#else
    out << "# Сборка без OpenSSL (HAVE_OPENSSL не определён) — "
           "расшифровка паролей недоступна, будут выведены только "
           "зашифрованные blob'ы.\n";
#endif

    const auto& logins = j["logins"];
    out << "# Total logins: " << logins.size() << "\n\n";

    for (size_t i = 0; i < logins.size(); ++i) {
        const auto& l = logins[i];
        std::string hostname = l.value("hostname", std::string{});
        std::string enc      = l.value("encrypted", std::string{});
        std::string formURL  = l.value("formSubmitURL", std::string{});
        std::int64_t tChange = l.value("timePasswordChanged", std::int64_t{0});

        out << "[" << (i + 1) << "] " << hostname << "\n";
        if (!formURL.empty())
            out << "    Form URL: " << formURL << "\n";

#ifdef HAVE_OPENSSL
        if (canDecrypt && !enc.empty()) {
            try {
                auto [user, pass] = decryptLogin(enc, masterKey);
                out << "    Username: " << user << "\n";
                out << "    Password: " << pass << "\n";
            } catch (const std::exception& e) {
                out << "    # Ошибка расшифровки: " << e.what() << "\n";
                out << "    Encrypted: " << enc << "\n";
            }
        } else
#endif
        {
            out << "    Encrypted: " << enc << "\n";
        }

        if (tChange > 0) {
            auto tp = std::chrono::system_clock::time_point{
                std::chrono::microseconds{tChange * 1000}};
            out << "    Changed: " << fmtTimeLocal(tp) << "\n";
        }
        out << "\n";
    }
}

// ---------------------- Автоопределение профиля ----------------------------

std::unique_ptr<BrowserProfile>
detectProfile(const fs::path& dir) {
    if (isRegularFile(dir / "places.sqlite"))
        return std::make_unique<FirefoxProfile>(dir);
    return nullptr;
}

namespace {

std::vector<fs::path> firefoxRoots() {
    std::vector<fs::path> roots;
#ifdef _WIN32
    if (const char* ad = std::getenv("APPDATA"); ad && *ad) {
        roots.push_back(fs::path(ad) / "Mozilla" / "Firefox");
    }
#else
    if (const char* home = std::getenv("HOME"); home && *home) {
        roots.push_back(fs::path(home) / ".mozilla" / "firefox");
    }
#endif
    return roots;
}

} // namespace

std::vector<fs::path> findFirefoxProfiles() {
    std::vector<fs::path> results;
    std::unordered_set<std::string> seen;

    auto addCandidate = [&](const fs::path& candidate) {
        if (candidate.empty() || !isRegularFile(candidate / "places.sqlite")) return;
        std::error_code ec;
        fs::path canon = fs::weakly_canonical(candidate, ec);
        if (ec) canon = candidate.lexically_normal();
        if (seen.insert(pathKey(canon)).second)
            results.push_back(canon);
    };

    for (const auto& root : firefoxRoots()) {
        if (!isDirectory(root)) continue;

        std::ifstream ini(root / "profiles.ini");
        if (ini) {
            bool inProfile = false, isRelative = true;
            fs::path profPath;
            auto flush = [&]() {
                if (!inProfile || profPath.empty()) return;
                addCandidate(isRelative ? root / profPath : profPath);
            };
            std::string line;
            while (std::getline(ini, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                line = trim(line);
                if (line.empty() || line[0] == ';' || line[0] == '#') continue;
                if (line.front() == '[' && line.back() == ']') {
                    flush();
                    inProfile = line.substr(1, line.size() - 2).rfind("Profile", 0) == 0;
                    isRelative = true;
                    profPath.clear();
                    continue;
                }
                if (!inProfile) continue;
                auto eq = line.find('=');
                if (eq == std::string::npos) continue;
                std::string key   = trim(line.substr(0, eq));
                std::string value = trim(line.substr(eq + 1));
                if (key == "Path")            profPath = fs::u8path(value);
                else if (key == "IsRelative") isRelative = (value != "0");
            }
            flush();
        }

        std::error_code ec;
        fs::path folder = root / "Profiles";
        if (isDirectory(folder)) {
            for (const auto& entry : fs::directory_iterator(folder, ec)) {
                if (ec) break;
                std::error_code se;
                if (entry.is_directory(se) && !se) addCandidate(entry.path());
            }
        }
    }

    std::sort(results.begin(), results.end(),
        [](const auto& a, const auto& b) { return a.u8string() < b.u8string(); });
    return results;
}

#ifdef _WIN32
std::vector<std::string> getUtf8CommandLineArgs(int& argc) {
    std::vector<std::string> result;
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv) {
        argc = 0;
        return result;
    }
    result.reserve(static_cast<std::size_t>(wargc));
    for (int i = 0; i < wargc; ++i) {
        const wchar_t* w = wargv[i];
        const int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
        std::string s;
        if (len > 1) {
            std::vector<char> buffer(static_cast<std::size_t>(len));
            WideCharToMultiByte(CP_UTF8, 0, w, -1, buffer.data(), len, nullptr, nullptr);
            s.assign(buffer.data(), static_cast<std::size_t>(len) - 1);
        }
        result.push_back(std::move(s));
    }
    LocalFree(wargv);
    argc = wargc;
    return result;
}
#endif