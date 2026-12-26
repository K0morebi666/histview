#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

struct HistoryEntry {
    std::string url;
    std::string title;
    std::int64_t visit_count = 0;
    std::chrono::system_clock::time_point last_visit{};
};

class BrowserProfile {
public:
    explicit BrowserProfile(std::filesystem::path path)
        : profilePath_(std::move(path)) {}
    virtual ~BrowserProfile() = default;

    virtual std::string browserName() const = 0;

    virtual std::vector<HistoryEntry> readHistory(
        int days, const std::string& searchText) const = 0;

    // Экспорт cookies профиля (plaintext, из cookies.sqlite).
    virtual void exportCookies(std::ostream& out) const = 0;

    // Экспорт сохранённых паролей (из logins.json; для расшифровки
    // нужен OpenSSL, иначе будут выведены base64-зашифрованные blob'ы).
    virtual void exportPasswords(std::ostream& out) const = 0;

    std::string profileName() const {
        return profilePath_.filename().u8string();
    }
    std::filesystem::path profilePath() const { return profilePath_; }

protected:
    std::filesystem::path profilePath_;
};

class FirefoxProfile final : public BrowserProfile {
public:
    using BrowserProfile::BrowserProfile;
    std::string browserName() const override { return "Firefox"; }
    std::vector<HistoryEntry> readHistory(
        int days, const std::string& searchText) const override;

    void exportCookies(std::ostream& out) const override;
    void exportPasswords(std::ostream& out) const override;
};

std::unique_ptr<BrowserProfile>
detectProfile(const std::filesystem::path& dir);

std::vector<std::filesystem::path> findFirefoxProfiles();

#ifdef _WIN32
// Возвращает argv в кодировке UTF-8, построенные из настоящей widechar
// командной строки процесса (а не из переданных main() argv/argc, которые
// на Windows приходят в кодировке системной "ANSI"-страницы и ломают
// кириллицу в путях и аргументах). argc не меняется, значение в нём же.
std::vector<std::string> getUtf8CommandLineArgs(int& argc);
#endif