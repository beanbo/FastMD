# FastMD 1.4.2

[English](#english) · [Русский](#русский)

## English

- **Markdown thumbnails in Explorer.** FastMD reads the stream supplied by Windows and renders a thumbnail that Explorer can reuse from its cache.
- **Explorer handler ownership.** Setup fills available preview and thumbnail slots independently for each supported Markdown extension. Uninstall removes the current copy’s entries while preserving handlers registered by another editor or a portable FastMD copy.
- **Documents in the installation folder.** Uninstall removes the files installed by setup and preserves documents saved there.

On the reference Windows 11 PC, the first frame took 62.5 ms for a 53 KB document and 63.6 ms for a 3.7 MB document. The empty Win32 window measured 61.7 and 61.7 ms respectively. Each median covers 12 launches with a warm cache. The maintainer accepted the startup budget exception for this release. [Benchmark record](https://github.com/beanbo/FastMD/blob/v1.4.2/bench/results/guard-v1.4.2.json)

Run `FastMD-Setup.exe` to install or update FastMD for your Windows account. For a portable copy, extract `FastMD-1.4.2-win-x64.zip` and run `FastMD.exe`. Each download has a SHA-256 checksum.

## Русский

- **Миниатюры Markdown в Проводнике.** FastMD читает поток, переданный Windows, и рисует миниатюру, которую Проводник может повторно взять из кэша.
- **Обработчики Проводника.** Установщик отдельно проверяет свободные места для предпросмотра и миниатюр каждого поддерживаемого расширения Markdown. При удалении FastMD снимает регистрацию своей копии и сохраняет записи другого редактора или переносной копии FastMD.
- **Документы в папке установки.** Деинсталлятор удаляет файлы пакета и сохраняет документы, записанные в эту папку.

На контрольном ПК с Windows 11 первый кадр появился за 62,5 мс для документа 53 КБ и за 63,6 мс для документа 3,7 МБ. Пустое окно Win32 показало 61,7 и 61,7 мс соответственно. Каждая медиана рассчитана по 12 запускам с прогретым кешем. Сопровождающий принял отклонение от бюджета запуска для этого выпуска. [Данные замера](https://github.com/beanbo/FastMD/blob/v1.4.2/bench/results/guard-v1.4.2.json)

Запустите `FastMD-Setup.exe`, чтобы установить или обновить FastMD для своей учётной записи Windows. Для переносной копии распакуйте `FastMD-1.4.2-win-x64.zip` и запустите `FastMD.exe`. К обеим загрузкам приложены контрольные суммы SHA-256.
