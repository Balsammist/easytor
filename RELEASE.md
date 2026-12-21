Общая сборка Mostik GUI 0.2.4 для Windows 11 x64 и Arch Linux x86_64.

**Windows.** Распакуйте весь `Mostik-Windows-x64-Portable.zip` и запустите `Mostik.exe`. Tor, Lyrebird и библиотеки GTK уже внутри. Настройки хранятся в `%LOCALAPPDATA%\Mostik`.

**Arch Linux.** Установите `mostik-gui-0.2.4-1-x86_64.pkg.tar.zst` через `pacman -U`. В релизе также есть архив исходников и SHA-256 для всех файлов.

Под Wine проверены запуск из распакованного ZIP, реальное подключение через Snowflake, запрос мостов через Moat, импорт QR из PNG и восстановление SOCKS5 на прежнем порту после имитации сбоя. На Linux прошли 20 тестов.

Нативная проверка Throne/TUN, камеры, переподключения Telegram, чата и голоса Discord/Vesktop остаётся открытой.
