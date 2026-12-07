# FastMD 1.4.1

[English](#english) · [Русский](#русский)

## English

Press **Ctrl+N** to start a new Markdown document. **Ctrl+S** lets you choose its filename. If FastMD closes unexpectedly before the first save, open FastMD without a file and choose **Restore** on the welcome screen to recover the journaled text.

- **Paste from the web.** Pasting into the rendered editor preserves links, quotes, lists and code blocks as Markdown. Even a short selection such as a single bold word can be saved and reopened for editing. The source editor pastes the clipboard’s plain text.
- **Switch documents.** After leaving a draft, edits to an existing file autosave normally, including edits made in source view. Back and Forward navigate saved files. The welcome screen fits its shortcut hints into one column in narrow windows.
- **Edit tables.** A row or column command acts only while the caret is in a table cell. Typing in the empty paragraph after a table keeps the document’s line endings intact.

On the reference Windows 11 PC, the first frame took 62.2 ms for a 53 KB document and 59.7 ms for a 3.7 MB document. The empty Win32 window measured 68.5 and 57.0 ms respectively. Each median covers 12 launches with a warm cache. [Benchmark record](https://github.com/beanbo/FastMD/blob/v1.4.1/bench/results/guard-v1.4.1.json)

Run `FastMD-Setup.exe` to install or update FastMD for your Windows account. For a portable copy, extract `FastMD-1.4.1-win-x64.zip` and run `FastMD.exe`. Each download has a SHA-256 checksum.

Thanks to programfolder for contributing the new document command, welcome hints and HTML paste. [Pull request #11](https://github.com/beanbo/FastMD/pull/11)

## Русский

Нажмите **Ctrl+N**, чтобы создать документ Markdown. По **Ctrl+S** можно выбрать имя файла. Если FastMD аварийно закроется до первого сохранения, запустите приложение без файла и нажмите **Восстановить** на начальном экране. FastMD вернёт текст, записанный в журнал черновика.

- **Вставка из браузера.** В режиме правки с оформлением ссылки, цитаты, списки и блоки кода преобразуются в Markdown. Даже одно выделенное жирным слово можно сохранить и снова открыть для редактирования. В режиме исходника вставляется обычный текст из буфера обмена.
- **Переход между документами.** Если после черновика открыть существующий файл, автосохранение работает и при редактировании исходника. Кнопки «Назад» и «Вперёд» ведут к сохранённым файлам. В узком окне подсказки начального экрана помещаются в одну колонку.
- **Правка таблиц.** Команды строк и столбцов действуют, когда курсор находится в ячейке. При вводе в пустом абзаце за таблицей переводы строк сохраняются корректно.

На контрольном ПК с Windows 11 первый кадр появился за 62,2 мс для документа 53 КБ и за 59,7 мс для документа 3,7 МБ. Пустое окно Win32 показало 68,5 и 57,0 мс соответственно. Каждая медиана рассчитана по 12 запускам с прогретым кешем. [Данные замера](https://github.com/beanbo/FastMD/blob/v1.4.1/bench/results/guard-v1.4.1.json)

Запустите `FastMD-Setup.exe`, чтобы установить или обновить FastMD для своей учётной записи Windows. Для переносной копии распакуйте `FastMD-1.4.1-win-x64.zip` и запустите `FastMD.exe`. К обеим загрузкам приложены контрольные суммы SHA-256.

Спасибо programfolder за создание документов, подсказки и вставку HTML. [Изменения в PR №11](https://github.com/beanbo/FastMD/pull/11)
