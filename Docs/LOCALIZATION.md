# Localization

Ready's interface is available in Italian, English, French, Spanish and German.

## Language

Settings › General › Language offers the system language or one of the five. "System" takes the
first of macOS's preferred languages that Ready has, and English when none matches. The choice is
stored in UserDefaults (`ready.interface.language`) and applies at the next start: the interface is
built once, in one language. `READY_LANGUAGE=it|en|fr|es|de` overrides both. Ready exports the
language it uses as `READY_LANGUAGE`, so the library scene on the external display and the helpers
it starts show the same language. Under XCTest the source texts are used, so tests do not depend on
the Mac's language.

## Writing texts

Every text a person reads goes through `loc` (module LauncherCore), written exactly once in the
source, usually in Italian:

```swift
title = loc("Chiudi sessione")
message = loc("Sessione terminata · codice %1$@", "\(status)")   // values: %1$@, %2$@ …
```

- Values are positional (`%1$@`, `%2$@`) so a translation can reorder them; pass Strings.
- No interpolation inside `loc(...)`: the text is the key of every translation.
- Identifiers, persisted values, log lines, paths and protocol strings are never wrapped.
- A text that is stored and shown later (a version's verification, a placeholder title) is written
  with `locKey("...")`, which keeps it as written, and shown with `loc(stored)`.
- A module without LauncherCore lists its displayed words in `Resources/Localization/extra-keys.json`;
  Ready translates them where it shows them.
- QML scenes use `Tr.t("...")` and `Tr.f("... %1$@", value)` from `ReadyStrings.js`.

## Translating

`Resources/Localization/<language>.json` maps each source text to the language's text
(`it.json` only for texts written in another language). After adding or changing texts:

```sh
python3 Scripts/localization.py extract      # keys.json from the source
python3 Scripts/localization.py missing de   # what German still lacks (JSON)
python3 Scripts/localization.py check        # all translated, placeholders equal, nothing stale
python3 Scripts/localization.py generate     # LocalizedTables.swift and ReadyStrings.js
python3 Scripts/localization.py unwrapped    # literals that look like interface text outside loc()
```

`check` fails on a missing translation, a stale entry or a placeholder that differs from the source;
`LocalizationTests` checks the generated tables as well. Product and technical names (Steam, Wine,
DXVK, Vulkan, DLSS, NVIDIA, AMD, macOS …) are not translated.
