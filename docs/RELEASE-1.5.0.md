# FastMD 1.5.0

[English](#english) · [Русский](#русский)

## English

**Windows x64.** FastMD can paint the first page as soon as the window is visible, while Windows finishes activating it. The editor still uses the system input method by default.

On the reference PC, median time to the first page fell from 93.6 to 77.9 ms for the 53 KiB file and from 91.9 to 78.3 ms for the 3.7 MB file. Both versions ran in the same round of 12 warm launches per file. In a separate VM test the full 3.7 MB model was ready about 11 ms later than in 1.4.3.

For local UTF-8 documents of at least 1 MiB, FastMD looks for a suitable heading in the first 128 KiB. When it finds one, you can read and scroll the opening section while the rest loads. If the boundary or encoding is unsuitable, FastMD reads the whole file first. The reader uses the block reader from WinZero 1.2.0.

Search updates when the rest of the text arrives. Editing, source view and task changes require a complete document. Switching files cancels the previous request. FastMD checks the identity of the file before replacing the opening section with the full document.

Ctrl+F now filters possible matches faster on x64. Zooming gives visible pictures priority. The updater verifies SHA-256, checks the bytes written to disk and keeps the previous installer if the download is interrupted.

The portable ZIP contains the viewer and its companion libraries. Extract them together. The installer targets the current Windows user. Both files have separate SHA-256 checksums.

[Startup measurements](https://github.com/beanbo/FastMD/blob/v1.5.0/bench/results/guard-v1.5.0.json) · [Large files](https://github.com/beanbo/FastMD/blob/v1.5.0/bench/results/guard-v1.5.0-large.json) · [Reader and search](https://github.com/beanbo/FastMD/blob/v1.5.0/bench/results/guard-v1.5.0-reader.json)

## Русский

**Windows x64.** FastMD показывает первую страницу, как только окно становится видимым. Windows в это время завершает активацию окна. Редактор по-прежнему поддерживает системные методы ввода.

На контрольном ПК медиана времени до первой страницы сократилась с 93,6 до 77,9 мс на файле 53 КиБ и с 91,9 до 78,3 мс на файле 3,7 МБ. Для каждой версии выполнили по 12 тёплых запусков на документ в одной серии. В отдельной проверке на виртуальной машине полная модель файла 3,7 МБ была готова примерно на 11 мс позже, чем в 1.4.3.

Для локальных документов UTF-8 объёмом от 1 МиБ FastMD ищет в первых 128 КиБ подходящий заголовок. Если он найден, начало можно читать и прокручивать, пока загружается остальной текст. Если граница или кодировка не подходят, программа сначала читает файл целиком. Для чтения по блокам используется WinZero 1.2.0.

Когда появляется остальной текст, поиск учитывает и его. Правка, переход к исходнику и изменение отметок задач требуют полной загрузки. При смене документа прежняя операция отменяется. Перед показом полного документа FastMD проверяет, что по этому пути остался тот же файл.

Ctrl+F быстрее находит возможные совпадения на x64. При изменении масштаба первыми обрабатываются видимые картинки. Программа обновления проверяет SHA-256 и сверяет записанные байты. При обрыве загрузки предыдущий установщик остаётся на месте.

Для переносной версии распакуйте ZIP вместе со всеми библиотеками. Установщик ставит программу для текущего пользователя Windows. У обоих файлов есть отдельные контрольные суммы SHA-256.

[Методика, результаты и ограничения](https://github.com/beanbo/FastMD/blob/v1.5.0/docs/MEASUREMENTS-1.5.0.ru.md)
