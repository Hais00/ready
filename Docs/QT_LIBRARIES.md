# Qt and the libraries deployed with it

What `Contents/Frameworks` and `Contents/PlugIns` of the complete app contain besides Ready's own
code, as of the build of 25 December 2026. `Scripts/bundle_third_party_notices.py` reads it from the
Homebrew packages the files came from, while Ready is packaged
([build guide](BUILD_READY_STACK.md#qt)).

| Package | Version | License | Source and SHA-256 |
|---|---|---|---|
| assimp | 5.4.3 | BSD-3-Clause AND CC-PDDC AND MIT AND BSL-1.0 AND Unlicense AND Zlib | https://github.com/assimp/assimp/archive/refs/tags/v5.4.3.tar.gz<br>`66dfbaee288f2bc43172440a55d0235dfc7bf885dda6435c038e8000e79582cb` |
| brotli | 1.2.0 | MIT | https://github.com/google/brotli/archive/refs/tags/v1.2.0.tar.gz<br>`816c96e8e8f193b40151dad7e8ff37b1221d019dbcb9c35cd3fadbfe6477dfec` |
| dbus | 1.16.2 | AFL-2.1 OR GPL-2.0-or-later | https://dbus.freedesktop.org/releases/dbus/dbus-1.16.2.tar.xz<br>`0ba2a1a4b16afe7bceb2c07e9ce99a8c2c3508e5dec290dbb643384bd6beb7e2` |
| double-conversion | 3.3.0 | BSD-3-Clause | https://github.com/google/double-conversion/archive/refs/tags/v3.3.0.tar.gz<br>`04ec44461850abbf33824da84978043b22554896b552c5fd11a9c5ae4b4d296e` |
| freetype | 2.14.1 | FTL | https://downloads.sourceforge.net/project/freetype/freetype2/2.14.1/freetype-2.14.1.tar.xz<br>`32427e8c471ac095853212a37aef816c60b42052d4d9e48230bab3bdf2936ccc` |
| gettext | 1.0 | GPL-3.0-or-later AND LGPL-2.1-or-later | https://ftpmirror.gnu.org/gnu/gettext/gettext-1.0.tar.gz<br>`85d99b79c981a404874c02e0342176cf75c7698e2b51fe41031cf6526d974f1a` |
| glib | 2.90.1 | LGPL-2.1-or-later | https://download.gnome.org/sources/glib/2.90/glib-2.90.1.tar.xz<br>`93c941aa17d5eb1d53fe838365f29a8b4e539c222a256d974ec8f30fc413e396` |
| graphite2 | 1.3.14 | MIT OR MPL-2.0 OR LGPL-2.1-or-later OR GPL-2.0-or-later | https://github.com/silnrsi/graphite/releases/download/1.3.14/graphite2-1.3.14.tgz<br>`f99d1c13aa5fa296898a181dff9b82fb25f6cc0933dbaa7a475d8109bd54209d` |
| harfbuzz | 12.2.0 | MIT | https://github.com/harfbuzz/harfbuzz/archive/refs/tags/12.2.0.tar.gz<br>`f63fc519f150465bd0bdafcdf3d0e9c23474f4c474171cd515ea1b3a72c081fb` |
| hunspell | 1.7.2 | MPL-1.1 OR GPL-2.0-or-later OR LGPL-2.1-or-later | https://github.com/hunspell/hunspell/releases/download/v1.7.2/hunspell-1.7.2.tar.gz<br>`11ddfa39afe28c28539fe65fc4f1592d410c1e9b6dd7d8a91ca25d85e9ec65b8` |
| icu4c@76 | 76.1 | Unicode-3.0 | https://github.com/unicode-org/icu/releases/download/release-76-1/icu4c-76_1-src.tgz<br>`dfacb46bfe4747410472ce3e1144bf28a102feeaa4e3875bac9b4c6cf30f4f3e` |
| jasper | 4.2.5 | JasPer-2.0 | https://github.com/jasper-software/jasper/releases/download/version-4.2.5/jasper-4.2.5.tar.gz<br>`6e49075b47204a9879600f85628a248cdb19abc1bb74d0b7a2177bcdb87c95eb` |
| jpeg-turbo | 3.1.4.1 | IJG AND Zlib AND BSD-3-Clause | https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/3.1.4.1/libjpeg-turbo-3.1.4.1.tar.gz<br>`ecae8008e2cc9ade2f2c1bb9d5e6d4fb73e7c433866a056bd82980741571a022` |
| libb2 | 0.98.1 | CC0-1.0 | https://github.com/BLAKE2/libb2/releases/download/v0.98.1/libb2-0.98.1.tar.gz<br>`53626fddce753c454a3fea581cbbc7fe9bbcf0bc70416d48fdbbf5d87ef6c72e` |
| libmng | 2.0.3 | Zlib | https://downloads.sourceforge.net/project/libmng/libmng-devel/2.0.3/libmng-2.0.3.tar.gz<br>`cf112a1fb02f5b1c0fce5cab11ea8243852c139e669c44014125874b14b7dfaa` |
| libpng | 1.6.58 | libpng-2.0 | https://downloads.sourceforge.net/project/libpng/libpng16/1.6.58/libpng-1.6.58.tar.xz<br>`28eb403f51f0f7405249132cecfe82ea5c0ef97f1b32c5a65828814ae0d34775` |
| libtiff | 4.7.1 | libtiff | https://download.osgeo.org/libtiff/tiff-4.7.1.tar.gz<br>`f698d94f3103da8ca7438d84e0344e453fe0ba3b7486e04c5bf7a9a3fabe9b69` |
| little-cms2 | 2.17 | MIT | https://downloads.sourceforge.net/project/lcms/lcms/2.17/lcms2-2.17.tar.gz<br>`d11af569e42a1baa1650d20ad61d12e41af4fead4aa7964a01f93b08b53ab074` |
| md4c | 0.5.2 | MIT | https://github.com/mity/md4c/archive/refs/tags/release-0.5.2.tar.gz<br>`55d0111d48fb11883aaee91465e642b8b640775a4d6993c2d0e7a8092758ef21` |
| pcre2 | 10.49 | BSD-3-Clause | https://github.com/PCRE2Project/pcre2/releases/download/pcre2-10.49/pcre2-10.49.tar.bz2<br>`53c156e1ba416a20da8e65395daa132da0d80e76910424caca3fcdae7831d384` |
| qt | 6.7.3 | BSD-3-Clause AND GFDL-1.3-no-invariants-only AND GPL-2.0-only AND (GPL-3.0-only WITH Qt-GPL-exception-1.0) AND LGPL-3.0-only | https://download.qt.io/official_releases/qt/6.7/6.7.3/single/qt-everywhere-src-6.7.3.tar.xz<br>`a3f1d257cbb14c6536585ffccf7c203ce7017418e1a0c2ed7c316c20c729c801` |
| sqlite | 3.54.0 | blessing | https://www.sqlite.org/2026/sqlite-autoconf-3540000.tar.gz<br>`134ec0802dda5795816e25d25872d20b312cb3973438c49b30bc40b7705ea9ed` |
| webp | 1.6.0 | BSD-3-Clause | https://storage.googleapis.com/downloads.webmproject.org/releases/webp/libwebp-1.6.0.tar.gz<br>`e4ab7009bf0629fd11982d4c2aa83964cf244cffba7347ecd39019a9e38c4564` |
| xz | 5.8.4 | 0BSD AND GPL-2.0-or-later | https://github.com/tukaani-project/xz/releases/download/v5.8.4/xz-5.8.4.tar.gz<br>`0014c7886930454fe8bd4228665b51af55eeae560ea135c9c4cd33f55b2591d9` |
| zstd | 1.5.7 | (BSD-3-Clause OR GPL-2.0-only) AND BSD-2-Clause AND MIT | https://github.com/facebook/zstd/archive/refs/tags/v1.5.7.tar.gz<br>`37d7284556b20954e56e1ca85b80226768902e2edabd3b649e9e72c0c9012ee3` |
