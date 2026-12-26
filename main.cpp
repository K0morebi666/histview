#include "browser_profile.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

struct Options {
    std::vector<fs::path> firefoxPaths;
    int  top = 20;
    int  days = 0;
    std::string search;
    fs::path jsonPath;
    bool exportJson   = false;
    bool showHelp     = false;
    bool agentMode    = false;

    fs::path cookiesOut;
    fs::path passwordsOut;
    bool exportCookies   = false;
    bool exportPasswords = false;
};

struct ProfileData {
    std::string browser;
    std::string name;
    std::string path;
    std::vector<HistoryEntry> history;
};

void printHelp() {
    std::cout
        << "HistView — просмотр истории Firefox\n\n"
        << "Использование:\n"
        << "  histview [--firefox <путь>] [--top N] [--days N]\n"
        << "           [--search <подстрока>] [--json <файл>|-] [--agent]\n"
        << "           [--cookies <файл>] [--passwords <файл>] [--help]\n\n"
        << "Параметры:\n"
        << "  --firefox <путь>   путь к профилю Firefox (можно повторять)\n"
        << "  --top N            сколько записей показывать (по умолчанию 20)\n"
        << "  --days N           только за последние N дней\n"
        << "  --search TEXT      поиск по URL или заголовку\n"
        << "  --json PATH        выгрузить результат в JSON; PATH \"-\" — в stdout\n"
        << "  --cookies <файл>   выгрузить cookies профиля в текстовый файл\n"
        << "  --passwords <файл> выгрузить сохранённые пароли в текстовый файл\n"
        << "  --agent            без оформленного текста; JSON компактный (для ИИ-агента/скриптов)\n"
        << "  --help, -h         справка\n\n"
        << "Без --firefox программа ищет профили Firefox по стандартным путям.\n";
}

bool parseIntArg(const std::string& s, int& out) {
    try {
        std::size_t pos = 0;
        int v = std::stoi(s, &pos);
        if (pos != s.size() || v < 1 || v > 36500) return false;
        out = v;
        return true;
    } catch (...) { return false; }
}

bool parseArgs(const std::vector<std::string>& args, Options& opt) {
    const std::size_t argc = args.size();
    for (std::size_t i = 0; i < argc; ++i) {
        const std::string& arg = args[i];
        if (arg == "--help" || arg == "-h") { opt.showHelp = true; return true; }

        if (arg == "--firefox") {
            if (i + 1 >= argc) {
                std::cerr << "Ошибка: после --firefox нужен путь.\n";
                return false;
            }
            opt.firefoxPaths.push_back(fs::u8path(args[++i]));
            continue;
        }
        if (arg == "--top" || arg == "--days") {
            if (i + 1 >= argc) {
                std::cerr << "Ошибка: после " << arg << " нужно число.\n";
                return false;
            }
            int v = 0;
            if (!parseIntArg(args[++i], v)) {
                std::cerr << "Ошибка: некорректное число для " << arg << ".\n";
                return false;
            }
            if (arg == "--top") opt.top  = v;
            else                opt.days = v;
            continue;
        }
        if (arg == "--search" || arg == "-s") {
            if (i + 1 >= argc) {
                std::cerr << "Ошибка: после --search нужен текст.\n";
                return false;
            }
            opt.search = args[++i];
            if (opt.search.empty()) {
                std::cerr << "Ошибка: пустой поисковый запрос.\n";
                return false;
            }
            continue;
        }
        if (arg == "--json") {
            if (i + 1 >= argc) {
                std::cerr << "Ошибка: после --json нужен путь.\n";
                return false;
            }
            opt.jsonPath   = fs::u8path(args[++i]);
            opt.exportJson = true;
            continue;
        }
        if (arg == "--cookies") {
            if (i + 1 >= argc) {
                std::cerr << "Ошибка: после --cookies нужен путь к файлу.\n";
                return false;
            }
            opt.cookiesOut    = fs::u8path(args[++i]);
            opt.exportCookies = true;
            continue;
        }
        if (arg == "--passwords") {
            if (i + 1 >= argc) {
                std::cerr << "Ошибка: после --passwords нужен путь к файлу.\n";
                return false;
            }
            opt.passwordsOut    = fs::u8path(args[++i]);
            opt.exportPasswords = true;
            continue;
        }
        if (arg == "--agent") {
            opt.agentMode = true;
            continue;
        }
        std::cerr << "Неизвестный параметр: " << arg << "\n";
        return false;
    }
    return true;
}

std::string formatTime(std::chrono::system_clock::time_point tp) {
    if (tp == std::chrono::system_clock::time_point{}) return "неизвестно";
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M");
    return oss.str();
}

std::string domainOf(const std::string& url) {
    std::size_t start = 0;
    const auto scheme = url.find("://");
    if (scheme != std::string::npos) start = scheme + 3;

    const auto end = url.find_first_of("/?#", start);
    std::string host = url.substr(start,
        end == std::string::npos ? std::string::npos : end - start);

    const auto at = host.rfind('@');
    if (at != std::string::npos) host = host.substr(at + 1);

    if (!host.empty() && host.front() != '[') {
        const auto colon = host.find(':');
        if (colon != std::string::npos) host.resize(colon);
    }

    std::transform(host.begin(), host.end(), host.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (host.rfind("www.", 0) == 0) host.erase(0, 4);
    return host.empty() ? "(без домена)" : host;
}

std::map<std::string, std::int64_t>
countDomains(const std::vector<ProfileData>& profiles) {
    std::map<std::string, std::int64_t> counts;
    for (const auto& p : profiles)
        for (const auto& e : p.history)
            counts[domainOf(e.url)] += e.visit_count;
    return counts;
}

void printProfiles(const std::vector<ProfileData>& profiles, int top) {
    for (const auto& p : profiles) {
        std::int64_t total = 0;
        for (const auto& e : p.history) total += e.visit_count;

        std::cout << "\n[" << p.browser << "] " << p.history.size()
                  << " записей (" << total << " посещений), профиль: "
                  << p.name << "\n";
        std::cout << "Путь: " << p.path << "\n";

        const std::size_t limit = std::min<std::size_t>(top, p.history.size());
        for (std::size_t i = 0; i < limit; ++i) {
            const auto& e = p.history[i];
            std::cout << "  " << e.url << "   "
                      << e.visit_count << " посещений   "
                      << formatTime(e.last_visit) << "\n";
            if (!e.title.empty())
                std::cout << "      " << e.title << "\n";
        }
        if (limit < p.history.size())
            std::cout << "  ... и ещё " << (p.history.size() - limit) << " записей\n";
    }
}

void printTopDomains(const std::map<std::string, std::int64_t>& counts) {
    std::vector<std::pair<std::string, std::int64_t>> sorted(
        counts.begin(), counts.end());
    std::sort(sorted.begin(), sorted.end(),
        [](const auto& a, const auto& b) {
            if (a.second != b.second) return a.second > b.second;
            return a.first < b.first;
        });

    std::cout << "\nТоп-10 доменов по посещениям:\n";
    if (sorted.empty()) { std::cout << "  нет данных\n"; return; }

    const std::size_t limit = std::min<std::size_t>(10, sorted.size());
    for (std::size_t i = 0; i < limit; ++i)
        std::cout << "  " << (i + 1) << ". " << sorted[i].first
                  << " — " << sorted[i].second << "\n";
}

bool exportJson(const Options& opt,
                const std::vector<ProfileData>& profiles,
                const std::map<std::string, std::int64_t>& domains) {
    json root;
    root["filters"] = {
        {"days",   opt.days},
        {"search", opt.search}
    };

    json profilesArr = json::array();
    for (const auto& p : profiles) {
        json pj;
        pj["browser"] = p.browser;
        pj["name"]    = p.name;
        pj["path"]    = p.path;

        json entries = json::array();
        for (const auto& e : p.history) {
            entries.push_back({
                {"url",         e.url},
                {"title",       e.title},
                {"visit_count", e.visit_count},
                {"last_visit",  formatTime(e.last_visit)}
            });
        }
        pj["entries"] = std::move(entries);
        profilesArr.push_back(std::move(pj));
    }
    root["profiles"] = std::move(profilesArr);

    std::vector<std::pair<std::string, std::int64_t>> sorted(
        domains.begin(), domains.end());
    std::sort(sorted.begin(), sorted.end(),
        [](const auto& a, const auto& b) {
            if (a.second != b.second) return a.second > b.second;
            return a.first < b.first;
        });

    json td = json::array();
    const std::size_t limit = std::min<std::size_t>(10, sorted.size());
    for (std::size_t i = 0; i < limit; ++i)
        td.push_back({{"domain", sorted[i].first}, {"visits", sorted[i].second}});
    root["top_domains"] = std::move(td);

    const std::string text = opt.agentMode ? root.dump() : root.dump(2);

    if (opt.jsonPath.u8string() == "-") {
        std::cout << text << '\n';
        return true;
    }

    std::ofstream f(opt.jsonPath, std::ios::binary);
    if (!f) {
        std::cerr << "Не удалось открыть " << opt.jsonPath.u8string() << "\n";
        return false;
    }
    f << text << '\n';
    if (!f) { std::cerr << "Ошибка записи JSON.\n"; return false; }

    if (!opt.agentMode)
        std::cout << "\nJSON сохранён: " << opt.jsonPath.u8string() << "\n";
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif

    std::vector<std::string> args;
#ifdef _WIN32
    (void)argv;
    int wargc = 0;
    auto rawArgs = getUtf8CommandLineArgs(wargc);
    if (wargc > 1) args.assign(rawArgs.begin() + 1, rawArgs.end());
#else
    args.assign(argv + 1, argv + argc);
#endif

    Options opt;
    if (!parseArgs(args, opt)) { printHelp(); return 2; }
    if (opt.showHelp) { printHelp(); return 0; }

    std::vector<fs::path> candidates;
    if (opt.firefoxPaths.empty()) {
        candidates = findFirefoxProfiles();
    } else {
        candidates = opt.firefoxPaths;
    }

    if (candidates.empty()) {
        std::cerr << "Не найдено ни одного профиля Firefox. Укажите путь через --firefox.\n";
        return 1;
    }

    std::vector<ProfileData> profiles;
    std::vector<std::unique_ptr<BrowserProfile>> profileObjs;
    for (const auto& path : candidates) {
        auto profile = detectProfile(path);
        if (!profile) {
            std::cerr << "Пропуск " << path.u8string()
                      << " — не похоже на профиль Firefox.\n";
            continue;
        }
        try {
            ProfileData pd;
            pd.browser = profile->browserName();
            pd.name    = profile->profileName();
            pd.path    = profile->profilePath().u8string();
            pd.history = profile->readHistory(opt.days, opt.search);
            profiles.push_back(std::move(pd));
            profileObjs.push_back(std::move(profile));
        } catch (const std::exception& e) {
            std::cerr << "Ошибка чтения " << path.u8string()
                      << ": " << e.what() << "\n";
        }
    }

    if (profiles.empty()) {
        std::cerr << "Не удалось прочитать ни один профиль Firefox.\n";
        return 1;
    }

    if (!opt.agentMode) {
        if (opt.days > 0)        std::cout << "Фильтр: последние " << opt.days << " дн.\n";
        if (!opt.search.empty()) std::cout << "Поиск: " << opt.search << "\n";

        printProfiles(profiles, opt.top);
    }

    auto domains = countDomains(profiles);

    if (!opt.agentMode)
        printTopDomains(domains);

    if (opt.exportJson && !exportJson(opt, profiles, domains))
        return 1;

    // -------- экспорт cookies --------
    if (opt.exportCookies) {
        std::ofstream f(opt.cookiesOut, std::ios::binary);
        if (!f) {
            std::cerr << "Не удалось открыть файл cookies: "
                      << opt.cookiesOut.u8string() << "\n";
            return 1;
        }
        try {
            for (const auto& p : profileObjs) p->exportCookies(f);
        } catch (const std::exception& e) {
            std::cerr << "Ошибка экспорта cookies: " << e.what() << "\n";
            return 1;
        }
        if (!opt.agentMode)
            std::cout << "\nCookies сохранены: "
                      << opt.cookiesOut.u8string() << "\n";
    }

    // -------- экспорт паролей --------
    if (opt.exportPasswords) {
        std::ofstream f(opt.passwordsOut, std::ios::binary);
        if (!f) {
            std::cerr << "Не удалось открыть файл паролей: "
                      << opt.passwordsOut.u8string() << "\n";
            return 1;
        }
        try {
            for (const auto& p : profileObjs) p->exportPasswords(f);
        } catch (const std::exception& e) {
            std::cerr << "Ошибка экспорта паролей: " << e.what() << "\n";
            return 1;
        }
        if (!opt.agentMode)
            std::cout << "\nПароли сохранены: "
                      << opt.passwordsOut.u8string() << "\n";
    }

    return 0;
}