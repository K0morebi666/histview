# HistView

Консольное приложение на C++17 для просмотра истории Firefox и формирования отчёта.

## Открытие в Visual Studio 2022

1. Установите **Visual Studio 2022** с workload **Разработка классических приложений на C++**.
2. В установщике VS убедитесь, что выбраны **C++ CMake tools for Windows** и Windows SDK.
3. Распакуйте архив в обычную папку.
4. Откройте Visual Studio → **Файл → Открыть → Папку** и выберите папку `HistViewFINAL` (в ней лежит `CMakeLists.txt`).
5. Дождитесь конфигурации CMake. При первой конфигурации CMake скачает SQLiteCpp и nlohmann/json, поэтому нужен интернет.
6. В списке запуска выберите `histview.exe` и нажмите **Ctrl+F5**.

Если Visual Studio спросит конфигурацию, выберите `windows-msvc` или `x64-Release`.

## Сборка из Developer PowerShell

Из корневой папки проекта:

```powershell
cmake --preset windows-msvc
cmake --build --preset windows-release
```

Исполняемый файл будет в:

```text
out/build/windows-msvc/Release/histview.exe
```

## Зависимости

- C++17 и CMake 3.20+
- SQLiteCpp (загружается автоматически через CMake FetchContent)
- nlohmann/json (загружается автоматически через CMake FetchContent)
- OpenSSL — необязательная зависимость для дополнительной криптографической функциональности; если не найдена, проект всё равно конфигурируется.

## Использование

```powershell
# Справка
.\out\build\windows-msvc\Release\histview.exe --help

# Отчёт по найденным профилям Firefox
.\out\build\windows-msvc\Release\histview.exe

# Последние 7 дней, до 50 записей
.\out\build\windows-msvc\Release\histview.exe --top 50 --days 7

# Поиск
.\out\build\windows-msvc\Release\histview.exe --search новости

# JSON в файл
.\out\build\windows-msvc\Release\histview.exe --json report.json
```

Для доступа к данным браузера используйте программу только со своими профилями или с явного разрешения владельца. Экспортированные данные браузера могут содержать конфиденциальную информацию; не публикуйте и не отправляйте такие файлы.
