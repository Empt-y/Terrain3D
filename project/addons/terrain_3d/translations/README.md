# Editor Translations

These files translate the editor tools, brush settings, menu, asset dock, directory setup, baking, and texture packing windows. Inspector properties, the class reference, and the streaming docks aren't translated yet.

The plugin uses its own `TranslationDomain`, `terrain3d.editor`, with the language of the Godot editor. It doesn't change the locale of your game, or add to the translations of Godot or other plugins. Text without a translation is shown in English.

To add a language:
1. Copy `terrain3d.pot`, name it after the locale, such as `fr.po`, and set `Language` and `Plural-Forms`.
2. Translate each `msgstr`. Keep placeholders like `%s`, line breaks, and trailing spaces. Leave shortcut keys out, as they are configurable and added later.
3. Add it to the domain in `_enter_tree()` in `src/editor_plugin.gd`.
4. Restart the editor.

In code, controls translate their text automatically. For text built from parts, translate the format string with `tr()` first. Popup windows need `set_translation_domain()`. Only translate displayed text, not node names, setting names, or paths.
