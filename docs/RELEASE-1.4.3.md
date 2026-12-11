# FastMD 1.4.3

[English](#english) · [Русский](#русский)

## English

- **Pictures from the clipboard.** Ctrl+V in edit mode now pastes a screenshot (PrintScreen, Win+Shift+S) or an image copied in a browser, Office or another program. FastMD saves it as `images/image-<date>-<time>.png` in the document's folder, creating the folder when it is missing, and puts `![image-…](images/image-….png)` at the caret. A PNG on the clipboard is written byte for byte, transparency included; a bitmap is encoded to PNG. Text on the clipboard still comes first, so cells copied from a spreadsheet paste as text. A new Ctrl+N draft asks to be saved first, since it has no folder yet. Undo removes the link and leaves the file in place.
- **Several pictures in a row.** A picture put in right after another one, while the caret stands on that picture, used to be refused. It now goes in as a paragraph of its own after it, whether it comes from the clipboard, a dropped file or the picture dialog.

Run `FastMD-Setup.exe` to install or update FastMD for your Windows account. For a portable copy, extract `FastMD-1.4.3-win-x64.zip` and run `FastMD.exe`. Each download has a SHA-256 checksum.

## Русский

- **Картинки из буфера обмена.** Ctrl+V в режиме правки теперь вставляет снимок экрана (PrintScreen, Win+Shift+S) или изображение, скопированное в браузере, Office или другой программе. FastMD сохраняет его как `images/image-<дата>-<время>.png` в папке документа (папка создаётся, если её нет) и вставляет у курсора `![image-…](images/image-….png)`. PNG из буфера записывается байт в байт, вместе с прозрачностью; растровое изображение перекодируется в PNG. Текст в буфере по-прежнему важнее, поэтому ячейки из таблицы вставляются текстом. Новый черновик Ctrl+N сначала просит сохранить документ: у него ещё нет папки. Отмена убирает ссылку, а файл остаётся.
- **Несколько картинок подряд.** Картинка, вставленная сразу после другой, пока курсор стоит на ней, раньше отклонялась. Теперь она встаёт отдельным абзацем следом — из буфера, перетаскиванием файла или через диалог.

Запустите `FastMD-Setup.exe`, чтобы установить или обновить FastMD для своей учётной записи Windows. Для переносной копии распакуйте `FastMD-1.4.3-win-x64.zip` и запустите `FastMD.exe`. К обеим загрузкам приложены контрольные суммы SHA-256.
