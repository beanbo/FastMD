# FastMD 1.4.0

[English](#english) · [Русский](#русский)

## English

Press **Ctrl+/** to switch between the rendered document and its Markdown source. Both views edit the same file and share saving, recovery and undo history. Use the source view to change a delimiter, paste literal Markdown or search for the markup itself. Enter inserts one line ending in the file’s format.

- **Open recent files** with **Ctrl+\\**. Choose a document in the sidebar and use **Alt+Left** to return. The files tab also works on documents without headings.
- **Resize table columns** by dragging a divider in the rendered editor. An inner divider trades width between its two columns. The right edge changes the table’s overall width. Widths apply to that table for the current session.
- **Type with Microsoft Pinyin** directly in either editor. Settings now include a Simplified Chinese interface and the Microsoft YaHei font. For reading-only sessions, `--no-ime` skips IME initialization in the document window.
- **Choose among three new themes** in Settings — Elegant (Ele), Nord (Nor) and Gruvbox (Warm). The orange FastMD icon has a transparent background and a transparent F.
- **Long lines of code parse faster.** Syntax highlighting now looks up keywords in a sorted list for each language.

Run `FastMD-Setup.exe` for a per-user installation. For a portable copy, extract `FastMD-1.4.0-win-x64.zip` and run `FastMD.exe`. Each download comes with a SHA-256 file. Existing installations with update checks enabled can find the release in Settings.

Thanks to programfolder for the original source editor, sidebar and appearance changes. [Contribution and review](https://github.com/beanbo/FastMD/pull/10)

## Русский

Нажмите **Ctrl+/**, чтобы переключиться между оформленным документом и его исходным Markdown. Оба режима редактируют один файл, используют общее сохранение, восстановление и историю отмены. В исходнике можно поправить звёздочку разметки, вставить Markdown как текст или найти сам разделитель. Enter добавляет один перенос строки в формате файла.

- **Открывайте недавние файлы** по **Ctrl+\\**. Выберите документ в боковой панели и нажмите **Alt+←**, чтобы вернуться. Вкладка файлов доступна и в документах без заголовков.
- **Меняйте ширину столбцов** мышью в оформленном редакторе. Внутренняя граница перераспределяет ширину между соседними столбцами, а правый край меняет ширину всей таблицы. Настройка действует для выбранной таблицы в текущем сеансе.
- **Вводите текст через Microsoft Pinyin** в обоих редакторах. В настройках появились интерфейс на упрощённом китайском и шрифт Microsoft YaHei. Для чтения можно запустить FastMD с параметром `--no-ime` и пропустить инициализацию IME в окне документа.
- **Выбирайте новые темы** Elegant (Ele), Nord (Nor) и Gruvbox (Warm) в настройках. У оранжевого значка FastMD прозрачны фон и буква F.
- **Длинные строки кода разбираются быстрее.** Подсветка ищет ключевые слова в отсортированном списке для каждого языка.

Для установки запустите `FastMD-Setup.exe`. Для переносной копии распакуйте `FastMD-1.4.0-win-x64.zip` и откройте `FastMD.exe`. Рядом с каждым файлом есть контрольная сумма SHA-256. В установленном FastMD с включённой проверкой обновлений выпуск появится в настройках.

Спасибо programfolder за исходную реализацию редактора, боковой панели и новых тем. [Вклад и обсуждение](https://github.com/beanbo/FastMD/pull/10)
