# Ready runtime

Ready launches native Mac games through macOS. The bundled engine runs Windows
games through Wine 12 arm64 and FEX. Find the shared runtime location under
**Impostazioni → Archiviazione → Cartella dei motori condivisi** and video
routing under **Impostazioni → Schermo**. See [OpenPCI](OPENPCI.md) for external GPUs.

At the first launch with this runtime, Ready runs `wineboot -u` on the game's
existing prefix. Moving a prefix from Wine 11.20 x86 to Wine 12 arm64 is a
one-way migration. Wine keeps the emulator for 32-bit programs that the registry
of such a prefix names, and the arm64 engine does not have it, so Ready first
puts `libwow64fex.dll` there.
