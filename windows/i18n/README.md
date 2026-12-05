# Ghostty for Windows: the host's translations

The Windows host's own strings (its menus, hints and dialogs, and the command palette strings that
Ghostty's `po/` files lack) are translated into Simplified Chinese, Traditional Chinese, Japanese
and French, one file per language:

| File | Language |
|---|---|
| `zh_CN.txt` | Simplified Chinese |
| `zh_TW.txt` | Traditional Chinese |
| `ja.txt` | Japanese |
| `fr.txt` | French |

These translations are **machine-made**: corrections are welcome. The palette's other strings
come from Ghostty's own `po/` translations and are corrected upstream, not here.

## Sending a correction

1. Find the line in the language's file: the English, a TAB, the translation.
2. Change only the translation (after the TAB); keep the English as it is, since the program
   looks a string up by it.
3. Run `python3 windows/i18n/gen.py` from the repository's root: it writes
   `windows/i18n_table.h`.
4. Send the change as a pull request or an issue to the Ghostty for Windows project, one
   language per change, with a word on why the new wording is better.

A string missing from a file shows in English in that language. English is always the fallback.
