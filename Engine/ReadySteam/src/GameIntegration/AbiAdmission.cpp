// SPDX-License-Identifier: GPL-3.0-only
#include "GameIntegration/AbiAdmission.hpp"

#include "Core/StringUtils.hpp"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace readysteam::game_integration {

namespace {

constexpr uint32_t kSetupExceptionPrefix = 0xA0520000u;

const char* kSteamClientAbiJson = R"JSON({
  "schema": 1,
  "scope": "Exact selected Windows client ABI for official win64 package 1792618285. Independently inspected; not general private ABI compatibility.",
  "files": {
    "steamclient.dll": "a9b8b9905889888787f9da18aa91550814cc36708129b3956af66e5dc037dc3f",
    "steamclient64.dll": "253e0a11a4415b38c78a42f7bdd6ecc426455f06c1ba6453a48090df3142dbbc",
    "tier0_s.dll": "affcd9b94f5155b0fb3ecde614056559a8592935d2aa7b6eefc8772989b7cdb3",
    "tier0_s64.dll": "8559e6bd32eb3fddd95079633272866deb292211ec4f7e69aeb0ec48fdafef72",
    "vstdlib_s.dll": "8495e7c62a4ef4617d6abb990b4d987d266abf6d0b1d04d4290b36575d670c31",
    "vstdlib_s64.dll": "f63f348bb18460b3046db5293a0646af593fc9a21e6a2b1743e7e5074722b564"
  },
  "images": [
    {
      "name": "steamclient.dll",
      "sha256": "a9b8b9905889888787f9da18aa91550814cc36708129b3956af66e5dc037dc3f",
      "bits": 32,
      "tables": [
        {
          "class": "CSteamClient",
          "vtableRVA": "0x1095610",
          "count": 81,
          "methods": [
            { "slot": 8, "name": "GetIClientUser", "RVA": "0x834d20", "codeBytes": 120, "codeSHA256": "b967eb8a40d4396788b1108877f0166ea2584585dfef97e17cc2f04cb0cf5e59" },
            { "slot": 17, "name": "GetIClientApps", "RVA": "0x8333c0", "codeBytes": 120, "codeSHA256": "dbdd534f71d388b9e47c2fdb8c515ea3a9896ad0cc0ef16a4155d9dddfddc9de" },
            { "slot": 19, "name": "RunFrame", "RVA": "0x835770", "codeBytes": 290, "codeSHA256": "2b7334882cbc4d4961dd85c0e6b9a4f68d81799eb49c5a7a70bae5fd1e90f9ba" }
          ]
        },
        {
          "class": "IClientUserMap",
          "vtableRVA": "0x106a43c",
          "count": 259,
          "methods": [
            { "slot": 4, "name": "BLoggedOn", "RVA": "0x649060", "codeBytes": 572, "codeSHA256": "cbadc45798b77e3c50393194ec3e7f60a61f70e4226c2499aaae775ae2056d62" },
            { "slot": 10, "name": "GetSteamID", "RVA": "0x68d020", "codeBytes": 436, "codeSHA256": "d975fa2b78d487e65e96fcc96c3a39501286f339f803b1bceb215e336920296a" },
            { "slot": 54, "name": "SetLoginInformation", "RVA": "0x75b0b0", "codeBytes": 290, "codeSHA256": "fb21facdb33bc86502db1791f5be83df3fe57109c908ca1ed5d14f0dda458dc8" },
            { "slot": 56, "name": "SetLoginToken", "RVA": "0x75b1e0", "codeBytes": 530, "codeSHA256": "362e06d2d1dc76bdf64dca738b6938cf00c75eb571f70827af494a1cd16de50f" },
            { "slot": 69, "name": "BUpdateAppOwnershipTicket", "RVA": "0x64c7a0", "codeBytes": 314, "codeSHA256": "d849751346e92859aa161e4255b68a5f2b5e602e60478d398d449984b423344b" },
            { "slot": 181, "name": "BIsSubscribedApp", "RVA": "0x6488d0", "codeBytes": 294, "codeSHA256": "44c83e5c795ee6e742a4d7e827fc5fefcc87db70b2fb38e66d205973b500c142" },
            { "slot": 182, "name": "GetSubscribedApps", "RVA": "0x68e580", "codeBytes": 342, "codeSHA256": "a396416ee68b65aad042f0e74cdbb522e0489c47cdd799c2b949939d3e17c1eb" }
          ]
        },
        {
          "class": "CAdapterSteamClient023",
          "vtableRVA": "0x1055998",
          "count": 38,
          "methods": [
            { "slot": 15, "name": "GetISteamApps", "RVA": "0x629210", "codeBytes": 140, "codeSHA256": "9058c7b8445c3df1c8f40d862ae7e758f7900a0602fe0d16aa5173e27fd75ccc" },
            { "slot": 22, "name": "BShutdownIfAllPipesClosed", "RVA": "0x6293a0", "codeBytes": 17, "codeSHA256": "33f6e877b7599b60f02427d237792a22b33008dbb77e65c01ef86052f4e7cc32" }
          ]
        },
        {
          "class": "CAdapterSteamApps009",
          "vtableRVA": "0x1054dd8",
          "count": 35,
          "methods": [
            { "slot": 6, "name": "BIsSubscribedApp", "RVA": "0x627d50", "codeBytes": 108, "codeSHA256": "74ebfb16d7234fa445d0ee6f00f4372bbda4f70c72c33b07174472af94a8419d" }
          ]
        },
        {
          "class": "IClientAppsMap",
          "vtableRVA": "0x106fd6c",
          "count": 16,
          "methods": [
            { "slot": 0, "name": "GetAppData", "RVA": "0x661be0", "codeBytes": 361, "codeSHA256": "c6fa18154fd99a5bd142d008e6aa5156284b1e8cb3e1ae868cd227b62bdc2890" },
            { "slot": 7, "name": "RequestAppInfoUpdate", "RVA": "0x745e90", "codeBytes": 313, "codeSHA256": "6573b5c33480dc8d4f8c7f945168b9624731798d49293908997913501f2ab1b6" }
          ]
        }
      ]
    },
    {
      "name": "steamclient64.dll",
      "sha256": "253e0a11a4415b38c78a42f7bdd6ecc426455f06c1ba6453a48090df3142dbbc",
      "bits": 64,
      "tables": [
        {
          "class": "CSteamClient",
          "vtableRVA": "0x1360960",
          "count": 81,
          "methods": [
            { "slot": 8, "name": "GetIClientUser", "RVA": "0x983670", "codeBytes": 157, "codeSHA256": "4a46ee286f7b48ff41c2f60e9b041ee2cdfc09bff44d1d4b0006175b57054197" },
            { "slot": 17, "name": "GetIClientApps", "RVA": "0x981450", "codeBytes": 157, "codeSHA256": "2a562bb03721f738252ac47d333e7b5aede474ec81e936c289481078b4730e43" },
            { "slot": 19, "name": "RunFrame", "RVA": "0x984550", "codeBytes": 11, "codeSHA256": "f013431a4c7e084e62fd4d857c076c32467c4952f343959c9b6b5606ad183177" }
          ]
        },
        {
          "class": "IClientUserMap",
          "vtableRVA": "0x13296e0",
          "count": 259,
          "methods": [
            { "slot": 4, "name": "BLoggedOn", "RVA": "0x747480", "codeBytes": 379, "codeSHA256": "8516f4196cf34fdc4cbd7728f84f3eb86d32fcba2a2fdaaf8f73ab270eadc6c2" },
            { "slot": 10, "name": "GetSteamID", "RVA": "0x7a23c0", "codeBytes": 383, "codeSHA256": "fd5218945922954fa06a4667dccc212d5b6c682a6bf3a6e5e730e3045dab7a6d" },
            { "slot": 54, "name": "SetLoginInformation", "RVA": "0x87c530", "codeBytes": 417, "codeSHA256": "cd8d4952b92e699c9f34d967edfede58e38651d705d761f917459ff6f43a7c11" },
            { "slot": 56, "name": "SetLoginToken", "RVA": "0x87c6e0", "codeBytes": 369, "codeSHA256": "e3dc43243186336943d82c136af5fe79894a6635b8ee20c32e530549e86ccd19" },
            { "slot": 69, "name": "BUpdateAppOwnershipTicket", "RVA": "0x74bfe0", "codeBytes": 396, "codeSHA256": "84c96e45b6560bb3e379a30337badcd29467b58ed88b4a39c0881c730cf54b6d" },
            { "slot": 181, "name": "BIsSubscribedApp", "RVA": "0x7469e0", "codeBytes": 412, "codeSHA256": "29971e04ed3c21f3d681615c1d168b9fbb6d615ac531c2d8d3c50de4b0f200b2" },
            { "slot": 182, "name": "GetSubscribedApps", "RVA": "0x7a3db0", "codeBytes": 434, "codeSHA256": "09e20dab1438c032e329cfcd5802af0c0002cde7e34713b321ecabe2470eba23" }
          ]
        },
        {
          "class": "CAdapterSteamClient023",
          "vtableRVA": "0x130ca80",
          "count": 38,
          "methods": [
            { "slot": 15, "name": "GetISteamApps", "RVA": "0x7201a0", "codeBytes": 26, "codeSHA256": "ea9bf2761c46941ceec3b1f63a820463d21220264fd0358ee37ebea0c2ace5ba" },
            { "slot": 22, "name": "BShutdownIfAllPipesClosed", "RVA": "0x720390", "codeBytes": 26, "codeSHA256": "9aeb2ca22ea0f8b9d2b3907333a2c20ba46a5a822c0060bace26c2bab02ad79e" }
          ]
        },
        {
          "class": "CAdapterSteamApps009",
          "vtableRVA": "0x130b568",
          "count": 35,
          "methods": [
            { "slot": 6, "name": "BIsSubscribedApp", "RVA": "0x71e8d0", "codeBytes": 129, "codeSHA256": "ee3b00a394dfc32639d18bfa7edadef82784e3cfe102a3ab2a60f4354b1211cd" }
          ]
        },
        {
          "class": "IClientAppsMap",
          "vtableRVA": "0x1330ae8",
          "count": 16,
          "methods": [
            { "slot": 0, "name": "GetAppData", "RVA": "0x768f80", "codeBytes": 462, "codeSHA256": "dd6cbbe87cd6f3d3f7d5a0be61c4d21ed952be619a1a483d7f17a8f0d6a8553c" },
            { "slot": 7, "name": "RequestAppInfoUpdate", "RVA": "0x860620", "codeBytes": 437, "codeSHA256": "21ef155a731e421b144b32671b88f6b5643404e0b527d30d68fa691e8055af25" }
          ]
        }
      ],
      "diagnosticUser": {
        "primaryVtableRVA": "0x1370030",
        "secondaryVtableRVA": "0x1370180",
        "secondaryOffset": 7792,
        "fieldOffsets": [9200, 9236]
      }
    }
  ]
})JSON";

const char* kSteamProbeAbiJson = R"JSON({
  "schema": 1,
  "scope": "Selected native Windows authentication ABI for the exact signed SteamCMD client inputs; not general client compatibility.",
  "files": {
    "steamclient.dll": "dd5cd49c4c7fa7187ae0c0d28cf0b1de234665d35ce1673d2b24b77c71250dab",
    "steamclient64.dll": "71b391fe9f3e2006cbc81a5c75eef3eb4186012deabfdb2c8b7e8d4850ecf640",
    "tier0_s.dll": "a55dd102547933009247095a8bab8885f8e76aef12b423721490b4d259ab6a17",
    "tier0_s64.dll": "af89cb6e94b20a5660d8f33427460fcd3b5e43e16b13372321d09cebab1288b8",
    "vstdlib_s.dll": "321d0c5dfd92baf5981dff354f49d582c6da412a41d4b1cccc0aa7b9e34c8f26",
    "vstdlib_s64.dll": "9bb287b195f0a246f68ea462371178d9a2ebc23b03df295606ef189910aee2d2"
  },
  "images": [
    {
      "name": "steamclient.dll",
      "sha256": "dd5cd49c4c7fa7187ae0c0d28cf0b1de234665d35ce1673d2b24b77c71250dab",
      "bits": 32,
      "tables": [
        {
          "class": "CSteamClient",
          "vtableRVA": "0x1002840",
          "count": 81,
          "methods": [
            { "slot": 8, "name": "GetIClientUser", "RVA": "0x7d9b60", "codeBytes": 120, "codeSHA256": "4d687c509e1220853b723445b123a914f7c47fbe8fafe218e2ca8588e35d9164" },
            { "slot": 17, "name": "GetIClientApps", "RVA": "0x7d82b0", "codeBytes": 120, "codeSHA256": "ddf362ff99063c2b637a4c7a32e5a9ca77b2d81350d1eae6aff8fa50345092dc" },
            { "slot": 19, "name": "RunFrame", "RVA": "0x7da550", "codeBytes": 290, "codeSHA256": "1a6392308f38e0904748b580376326cff4a2b24a3e21ee755caa6da4bd5cba07" }
          ]
        },
        {
          "class": "IClientUserMap",
          "vtableRVA": "0xfd9e2c",
          "count": 260,
          "methods": [
            { "slot": 4, "name": "BLoggedOn", "RVA": "0x5fd520", "codeBytes": 572, "codeSHA256": "6faacd367a335c604d0adbbb3290817cae5ca09acbaf356f601a77097ed3c5ad" },
            { "slot": 10, "name": "GetSteamID", "RVA": "0x640a80", "codeBytes": 436, "codeSHA256": "5c8ef3b91618c5346261bc8b23de44381787db54ee166f3702e1a4e50052c7f4" },
            { "slot": 54, "name": "SetLoginInformation", "RVA": "0x705340", "codeBytes": 290, "codeSHA256": "e951e3c44910dc7cb76df9de07ade38265dc166bcc0fa5a6de46bec3d8e5416e" },
            { "slot": 56, "name": "SetLoginToken", "RVA": "0x705470", "codeBytes": 530, "codeSHA256": "1de2e2464deee08c5c8240500e0a0577b94c24c0fb06a7ef460a62570d99ab5f" },
            { "slot": 69, "name": "BUpdateAppOwnershipTicket", "RVA": "0x600650", "codeBytes": 314, "codeSHA256": "2fabeba85ccf847a38c54a4b7661aa3cc9359076966fb8b4c80610b650a9973c" },
            { "slot": 181, "name": "BIsSubscribedApp", "RVA": "0x5fcd90", "codeBytes": 294, "codeSHA256": "2c6a402b0bf6ec798e8e16e2baf10202e312786bc9e5465c8643a7c12d978c3e" },
            { "slot": 182, "name": "GetSubscribedApps", "RVA": "0x641fe0", "codeBytes": 342, "codeSHA256": "b658eaf182681eafea373b24304166fc1cedab1a80f1ad7cd9751db6863f0bf8" }
          ]
        },
        {
          "class": "CAdapterSteamClient023",
          "vtableRVA": "0xfc59a4",
          "count": 38,
          "methods": [
            { "slot": 15, "name": "GetISteamApps", "RVA": "0x5ddaf0", "codeBytes": 140, "codeSHA256": "65ec8fce706c462b2f53a78be7d4e391856bf239e29184ad620ee74627dd5625" },
            { "slot": 22, "name": "BShutdownIfAllPipesClosed", "RVA": "0x5ddc80", "codeBytes": 17, "codeSHA256": "57f7306257fbe9dad9927a613d47f87d9649e9a4f9ed3af8b77befc17d1f1d36" }
          ]
        },
        {
          "class": "CAdapterSteamApps009",
          "vtableRVA": "0xfc4de8",
          "count": 33,
          "methods": [
            { "slot": 6, "name": "BIsSubscribedApp", "RVA": "0x5dc950", "codeBytes": 225, "codeSHA256": "17f86cdf27062092d43bba801e4aa175357715adc0e9b46b4dcd4cb1e8e96f62" }
          ]
        },
        {
          "class": "IClientAppsMap",
          "vtableRVA": "0xfdf71c",
          "count": 16,
          "methods": [
            { "slot": 0, "name": "GetAppData", "RVA": "0x615670", "codeBytes": 361, "codeSHA256": "961a917bd24b641d339594537da38f3c3a661c5512971c710f54d54c10b54207" },
            { "slot": 7, "name": "RequestAppInfoUpdate", "RVA": "0x6f06e0", "codeBytes": 313, "codeSHA256": "d732e5a4b9b6cf5286bcf0ebcf07b01a4f0480a3d0d8e8ade979ea59ed58a268" }
          ]
        }
      ]
    },
    {
      "name": "steamclient64.dll",
      "sha256": "71b391fe9f3e2006cbc81a5c75eef3eb4186012deabfdb2c8b7e8d4850ecf640",
      "bits": 64,
      "tables": [
        {
          "class": "CSteamClient",
          "vtableRVA": "0x12ec718",
          "count": 81,
          "methods": [
            { "slot": 8, "name": "GetIClientUser", "RVA": "0x9450e0", "codeBytes": 157, "codeSHA256": "1873bcf5b72b71a9ef4642de728d5ca9e3408f2c0d9706f42db19d617d37a070" },
            { "slot": 17, "name": "GetIClientApps", "RVA": "0x942f70", "codeBytes": 157, "codeSHA256": "c0edf1ce7c90523474c4cef563270efb631fc942a6924de390e84b848d21eb6d" },
            { "slot": 19, "name": "RunFrame", "RVA": "0x945e30", "codeBytes": 11, "codeSHA256": "1de296fed16d568b99ccdcde3a280b3c30a4a18d3616af465236aa59333638cd" }
          ]
        },
        {
          "class": "IClientUserMap",
          "vtableRVA": "0x12b8938",
          "count": 260,
          "methods": [
            { "slot": 4, "name": "BLoggedOn", "RVA": "0x719dc0", "codeBytes": 375, "codeSHA256": "cd9322d07aca338a61c4e2e69e78fc4f1c2351101cd127ae3a787aed3c397a95" },
            { "slot": 10, "name": "GetSteamID", "RVA": "0x773a80", "codeBytes": 379, "codeSHA256": "80dc20cc568304c48ea7c731b84a17a553fb4bafd1f77b4c190c603bfee6dbd9" },
            { "slot": 49, "name": "BHasCachedCredentials", "RVA": "0x712af0", "codeBytes": 64, "codeSHA256": "786e60e3f38f9cfb010dd714e531abdf5faa7cb205a0be5bb8dc5571fd341428" },
            { "slot": 50, "name": "SetAccountNameForCachedCredentialLogin", "RVA": "0x8352d0", "codeBytes": 64, "codeSHA256": "bb997f83d41b3cdbb25e27cd157770ec4dea1146a18b8d3ee4e5e4109526b238" },
            { "slot": 54, "name": "SetLoginInformation", "RVA": "0x845810", "codeBytes": 413, "codeSHA256": "9fd05753f5d68eba53610ca004d1ffa85aca0281d046435e6dbe0224c07dd6ef" },
            { "slot": 56, "name": "SetLoginToken", "RVA": "0x8459b0", "codeBytes": 365, "codeSHA256": "f15a991e02072e52114548d5cdf692f795801fe5b5e065b78176d5557ebd050a" },
            { "slot": 69, "name": "BUpdateAppOwnershipTicket", "RVA": "0x71e090", "codeBytes": 392, "codeSHA256": "5c3d43965a65a96f7fb08ae273b8600d29a7bfdef17904448ea9b0ce3f516f5e" },
            { "slot": 181, "name": "BIsSubscribedApp", "RVA": "0x719320", "codeBytes": 408, "codeSHA256": "b51f727751f9de49950b16605c92f94bcf1d2e913beab2dd7f2f26e6ba1ca029" },
            { "slot": 182, "name": "GetSubscribedApps", "RVA": "0x775440", "codeBytes": 430, "codeSHA256": "1d0107f21946dd598ac788acd80ed73cebcb828c6cb1c9e0c0faa226447f4d4d" }
          ]
        },
        {
          "class": "CAdapterSteamClient023",
          "vtableRVA": "0x129c5a8",
          "count": 38,
          "methods": [
            { "slot": 15, "name": "GetISteamApps", "RVA": "0x6f2260", "codeBytes": 26, "codeSHA256": "9d502298eac849ae170e6a2d8f0628ff5f5bf81823f589b488cc3866ad6e42b3" },
            { "slot": 22, "name": "BShutdownIfAllPipesClosed", "RVA": "0x6f2460", "codeBytes": 26, "codeSHA256": "a5dca0c408ef392febbd82be8451f8fb156e187cde758b7b0dce9b6aedfa895d" }
          ]
        },
        {
          "class": "CAdapterSteamApps009",
          "vtableRVA": "0x129b088",
          "count": 33,
          "methods": [
            { "slot": 6, "name": "BIsSubscribedApp", "RVA": "0x6f0c10", "codeBytes": 115, "codeSHA256": "50a95e09c2da2d29408d81767de11b7f53ac89c9c24cd5b42f40eefbad8f4151" }
          ]
        },
        {
          "class": "IClientAppsMap",
          "vtableRVA": "0x12bfce8",
          "count": 16,
          "methods": [
            { "slot": 0, "name": "GetAppData", "RVA": "0x73a8b0", "codeBytes": 458, "codeSHA256": "b2066d8fb6d042e5b46a92856f29079d605de944e777df1f3ea66f56ecca4206" },
            { "slot": 7, "name": "RequestAppInfoUpdate", "RVA": "0x82a230", "codeBytes": 433, "codeSHA256": "a5d862e96fe21798ec0621a2fd55baa71a1bb76461eaf9e9461a2e7a986831b3" }
          ]
        }
      ]
    }
  ]
})JSON";

bool parse_hex_u64(std::string_view text, uint64_t& out) noexcept {
    if (text.size() <= 2 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X')) {
        return false;
    }
    uint64_t val = 0;
    for (size_t i = 2; i < text.size(); ++i) {
        const char c = text[i];
        uint64_t nib = 0;
        if (c >= '0' && c <= '9') nib = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') nib = static_cast<uint64_t>(10 + (c - 'a'));
        else if (c >= 'A' && c <= 'F') nib = static_cast<uint64_t>(10 + (c - 'A'));
        else return false;
        if (val > (std::numeric_limits<uint64_t>::max() >> 4)) {
            return false;
        }
        val = (val << 4) | nib;
    }
    out = val;
    return true;
}

struct EvpMdCtxDeleter {
    void operator()(EVP_MD_CTX* ctx) const noexcept { EVP_MD_CTX_free(ctx); }
};
using EvpMdCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;

std::vector<std::string> provider_file_names(int32_t bits) {
    if (bits == 64) {
        return {"steamclient64.dll", "tier0_s64.dll", "vstdlib_s64.dll"};
    }
    return {"steamclient.dll", "tier0_s.dll", "vstdlib_s.dll"};
}

bool is_path_within_root(std::string_view canonical_root, std::string_view canonical_path) noexcept {
    if (canonical_root.empty() || canonical_path.size() <= canonical_root.size()) {
        return false;
    }
#if defined(_WIN32)
    if (!core::ascii_iequals(canonical_path.substr(0, canonical_root.size()), canonical_root)) {
        return false;
    }
    const char sep = canonical_path[canonical_root.size()];
    return canonical_root.back() == '\\' || canonical_root.back() == '/' || sep == '\\' || sep == '/';
#else
    if (canonical_path.substr(0, canonical_root.size()) != canonical_root) {
        return false;
    }
    return canonical_root == "/" || canonical_path[canonical_root.size()] == '/';
#endif
}

} // namespace

const AbiMethodSpec* AbiTableSpec::find_method(int32_t slot) const noexcept {
    for (const auto& m : methods) {
        if (m.slot == slot) {
            return &m;
        }
    }
    return nullptr;
}

const AbiTableSpec* AbiImageSpec::find_table(std::string_view class_name) const noexcept {
    for (const auto& t : tables) {
        if (t.class_name == class_name) {
            return &t;
        }
    }
    return nullptr;
}

bool AbiMap::parse_json(std::string_view json_text, AbiMap& out_map) {
    out_map = AbiMap{};
    try {
        const auto doc = nlohmann::json::parse(json_text);
        if (!doc.is_object()) {
            return false;
        }
        out_map.schema = doc.value("schema", 0u);
        out_map.scope = doc.value("scope", std::string{});
        if (!doc.contains("files") || !doc["files"].is_object() ||
            !doc.contains("images") || !doc["images"].is_array()) {
            return false;
        }

        for (auto it = doc["files"].begin(); it != doc["files"].end(); ++it) {
            if (!it.value().is_string()) {
                return false;
            }
            std::string hash = core::ascii_tolower(it.value().get<std::string>());
            if (!AbiAdmission::is_valid_sha256_hex(hash)) {
                return false;
            }
            out_map.files.emplace(it.key(), std::move(hash));
        }

        for (const auto& img_json : doc["images"]) {
            if (!img_json.is_object()) {
                return false;
            }
            AbiImageSpec img;
            img.name = img_json.value("name", std::string{});
            img.sha256 = core::ascii_tolower(img_json.value("sha256", std::string{}));
            img.bits = img_json.value("bits", 0);
            if (img.name.empty() || !AbiAdmission::is_valid_sha256_hex(img.sha256) ||
                (img.bits != 32 && img.bits != 64)) {
                return false;
            }
            if (!img_json.contains("tables") || !img_json["tables"].is_array()) {
                return false;
            }
            for (const auto& tbl_json : img_json["tables"]) {
                if (!tbl_json.is_object()) {
                    return false;
                }
                AbiTableSpec tbl;
                tbl.class_name = tbl_json.value("class", std::string{});
                const std::string vtable_hex = tbl_json.value("vtableRVA", std::string{});
                tbl.count = tbl_json.value("count", 0u);
                if (tbl.class_name.empty() || !parse_hex_u64(vtable_hex, tbl.vtable_rva)) {
                    return false;
                }
                if (!tbl_json.contains("methods") || !tbl_json["methods"].is_array()) {
                    return false;
                }
                for (const auto& m_json : tbl_json["methods"]) {
                    if (!m_json.is_object()) {
                        return false;
                    }
                    AbiMethodSpec m;
                    m.slot = m_json.value("slot", -1);
                    m.name = m_json.value("name", std::string{});
                    const std::string rva_hex = m_json.value("RVA", std::string{});
                    m.code_bytes = m_json.value("codeBytes", 0u);
                    m.code_sha256 = core::ascii_tolower(m_json.value("codeSHA256", std::string{}));
                    if (m.slot < 0 || !parse_hex_u64(rva_hex, m.rva)) {
                        return false;
                    }
                    tbl.methods.push_back(std::move(m));
                }
                img.tables.push_back(std::move(tbl));
            }
            if (img_json.contains("diagnosticUser") && img_json["diagnosticUser"].is_object()) {
                const auto& diag_json = img_json["diagnosticUser"];
                AbiDiagnosticUserSpec diag;
                if (!parse_hex_u64(diag_json.value("primaryVtableRVA", std::string{}), diag.primary_vtable_rva) ||
                    !parse_hex_u64(diag_json.value("secondaryVtableRVA", std::string{}), diag.secondary_vtable_rva)) {
                    return false;
                }
                diag.secondary_offset = diag_json.value("secondaryOffset", 0u);
                if (diag_json.contains("fieldOffsets") && diag_json["fieldOffsets"].is_array()) {
                    for (const auto& off : diag_json["fieldOffsets"]) {
                        diag.field_offsets.push_back(off.get<uint32_t>());
                    }
                }
                img.diagnostic_user = std::move(diag);
            }
            out_map.images.push_back(std::move(img));
        }
        return !out_map.images.empty();
    } catch (...) {
        out_map = AbiMap{};
        return false;
    }
}

const std::vector<AbiMap>& AbiMap::built_in_maps() {
    static const std::vector<AbiMap> kMaps = []() {
        std::vector<AbiMap> maps;
        AbiMap probe_map;
        if (AbiMap::parse_json(kSteamProbeAbiJson, probe_map)) {
            maps.push_back(std::move(probe_map));
        }
        AbiMap client_map;
        if (AbiMap::parse_json(kSteamClientAbiJson, client_map)) {
            maps.push_back(std::move(client_map));
        }
        return maps;
    }();
    return kMaps;
}

bool AbiAdmission::is_valid_sha256_hex(std::string_view hex) noexcept {
    if (hex.size() != 64) {
        return false;
    }
    for (unsigned char c : hex) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) {
            return false;
        }
    }
    return true;
}

namespace {

struct FileSnapshot {
#if defined(_WIN32)
    BY_HANDLE_FILE_INFORMATION info{};
    int64_t change_time{0};
    std::string final_path;

    bool same_object(const FileSnapshot& other) const noexcept {
        return info.dwFileAttributes == other.info.dwFileAttributes &&
               info.dwVolumeSerialNumber == other.info.dwVolumeSerialNumber &&
               info.nFileIndexHigh == other.info.nFileIndexHigh &&
               info.nFileIndexLow == other.info.nFileIndexLow &&
               info.ftCreationTime.dwHighDateTime == other.info.ftCreationTime.dwHighDateTime &&
               info.ftCreationTime.dwLowDateTime == other.info.ftCreationTime.dwLowDateTime &&
               core::ascii_iequals(final_path, other.final_path);
    }

    bool same(const FileSnapshot& other) const noexcept {
        return same_object(other) &&
               info.nFileSizeHigh == other.info.nFileSizeHigh &&
               info.nFileSizeLow == other.info.nFileSizeLow &&
               info.ftLastWriteTime.dwHighDateTime == other.info.ftLastWriteTime.dwHighDateTime &&
               info.ftLastWriteTime.dwLowDateTime == other.info.ftLastWriteTime.dwLowDateTime &&
               change_time == other.change_time;
    }
#else
    dev_t dev{0};
    ino_t ino{0};
    off_t size{0};
    int64_t mtime_sec{0};
    int64_t mtime_nsec{0};
    int64_t ctime_sec{0};
    int64_t ctime_nsec{0};
    std::string final_path;

    bool same_object(const FileSnapshot& other) const noexcept {
        return dev == other.dev && ino == other.ino && final_path == other.final_path;
    }

    bool same(const FileSnapshot& other) const noexcept {
        return same_object(other) &&
               size == other.size &&
               mtime_sec == other.mtime_sec &&
               mtime_nsec == other.mtime_nsec &&
               ctime_sec == other.ctime_sec &&
               ctime_nsec == other.ctime_nsec;
    }
#endif
};

} // namespace

struct AbiProviderAdmission::Impl {
    using Snapshot = FileSnapshot;
#if defined(_WIN32)
    struct HeldHandle {
        HANDLE handle{INVALID_HANDLE_VALUE};
        std::string name;
        std::string path;
        std::string sha256;
        Snapshot snapshot;
        bool is_dir{false};
    };
#else
    struct HeldHandle {
        int fd{-1};
        std::string name;
        std::string path;
        std::string sha256;
        Snapshot snapshot;
        bool is_dir{false};
    };
#endif

    std::vector<HeldHandle> dirs;
    std::vector<HeldHandle> files;

    ~Impl() { close(); }

    void close() noexcept {
#if defined(_WIN32)
        for (auto& f : files) {
            if (f.handle != INVALID_HANDLE_VALUE && f.handle != nullptr) {
                CloseHandle(f.handle);
                f.handle = INVALID_HANDLE_VALUE;
            }
        }
        for (auto& d : dirs) {
            if (d.handle != INVALID_HANDLE_VALUE && d.handle != nullptr) {
                CloseHandle(d.handle);
                d.handle = INVALID_HANDLE_VALUE;
            }
        }
#else
        for (auto& f : files) {
            if (f.fd >= 0) {
                ::close(f.fd);
                f.fd = -1;
            }
        }
        for (auto& d : dirs) {
            if (d.fd >= 0) {
                ::close(d.fd);
                d.fd = -1;
            }
        }
#endif
        files.clear();
        dirs.clear();
    }
};

namespace {

#if defined(_WIN32)
std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring w(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), needed);
    return w;
}

std::string wide_to_utf8(std::wstring_view w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string s(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), needed, nullptr, nullptr);
    return s;
}

HANDLE open_win32_handle(const std::string& path, bool directory, AbiAdmissionError& out_err) noexcept {
    std::wstring wpath = utf8_to_wide(path);
    if (wpath.empty()) {
        out_err = AbiAdmissionError::InvalidArgument;
        return INVALID_HANDLE_VALUE;
    }
    const DWORD access = directory ? 0x80u : GENERIC_READ;
    const DWORD share = directory ? (FILE_SHARE_READ | FILE_SHARE_WRITE) : FILE_SHARE_READ;
    const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : FILE_FLAG_SEQUENTIAL_SCAN);
    HANDLE h = CreateFileW(wpath.c_str(), access, share, nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        out_err = AbiAdmissionError::OpenFailed;
    } else {
        out_err = AbiAdmissionError::Ok;
    }
    return h;
}

AbiAdmissionError inspect_win32_handle(
    HANDLE h,
    bool directory,
    FileSnapshot& out_snap) noexcept {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info)) {
        return AbiAdmissionError::MetadataUnavailable;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return AbiAdmissionError::SymlinkOrReparseRejected;
    }
    if (((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory) {
        return AbiAdmissionError::SymlinkOrReparseRejected;
    }
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof(basic)) ||
        basic.FileAttributes != info.dwFileAttributes) {
        return AbiAdmissionError::MetadataUnavailable;
    }
    std::wstring buf(32768, L'\0');
    DWORD len = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), 0);
    if (len == 0 || len >= buf.size()) {
        return AbiAdmissionError::MetadataUnavailable;
    }
    buf.resize(len);
    std::string final_path = wide_to_utf8(buf);
    if (core::ascii_iequals(final_path.substr(0, 8), R"(\\?\UNC\)")) {
        final_path = R"(\\)" + final_path.substr(8);
    } else if (final_path.substr(0, 4) == R"(\\?\)") {
        final_path = final_path.substr(4);
    }
    std::error_code ec;
    auto abs_p = std::filesystem::weakly_canonical(std::filesystem::path(final_path), ec);
    out_snap.info = info;
    out_snap.change_time = basic.ChangeTime.QuadPart;
    out_snap.final_path = ec ? final_path : abs_p.string();
    return AbiAdmissionError::Ok;
}

AbiAdmissionError hash_win32_handle(HANDLE h, std::string& out_hex) noexcept {
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN)) {
        return AbiAdmissionError::OpenFailed;
    }
    EvpMdCtxPtr ctx(EVP_MD_CTX_new());
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
        return AbiAdmissionError::MetadataUnavailable;
    }
    std::array<uint8_t, 65536> buf{};
    for (;;) {
        DWORD read_bytes = 0;
        if (!ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &read_bytes, nullptr)) {
            return AbiAdmissionError::OpenFailed;
        }
        if (read_bytes == 0) {
            break;
        }
        if (EVP_DigestUpdate(ctx.get(), buf.data(), read_bytes) != 1) {
            return AbiAdmissionError::MetadataUnavailable;
        }
    }
    std::array<uint8_t, 32> digest{};
    unsigned int out_len = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &out_len) != 1 || out_len != digest.size()) {
        return AbiAdmissionError::MetadataUnavailable;
    }
    out_hex = core::hex_encode(digest, false);
    return AbiAdmissionError::Ok;
}
#else
AbiAdmissionError inspect_posix_fd(
    int fd,
    const std::string& expected_path,
    bool directory,
    FileSnapshot& out_snap) noexcept {
    struct stat lst{};
    if (::lstat(expected_path.c_str(), &lst) != 0) {
        return AbiAdmissionError::OpenFailed;
    }
    if (S_ISLNK(lst.st_mode)) {
        return AbiAdmissionError::SymlinkOrReparseRejected;
    }
    struct stat fst{};
    if (::fstat(fd, &fst) != 0) {
        return AbiAdmissionError::MetadataUnavailable;
    }
    if (lst.st_dev != fst.st_dev || lst.st_ino != fst.st_ino) {
        return AbiAdmissionError::SymlinkOrReparseRejected;
    }
    if (directory ? !S_ISDIR(fst.st_mode) : !S_ISREG(fst.st_mode)) {
        return AbiAdmissionError::SymlinkOrReparseRejected;
    }
    char resolved[PATH_MAX]{};
    if (!::realpath(expected_path.c_str(), resolved)) {
        return AbiAdmissionError::PathEscapeRejected;
    }
    out_snap.dev = fst.st_dev;
    out_snap.ino = fst.st_ino;
    out_snap.size = fst.st_size;
#if defined(__APPLE__)
    out_snap.mtime_sec = fst.st_mtimespec.tv_sec;
    out_snap.mtime_nsec = fst.st_mtimespec.tv_nsec;
    out_snap.ctime_sec = fst.st_ctimespec.tv_sec;
    out_snap.ctime_nsec = fst.st_ctimespec.tv_nsec;
#else
    out_snap.mtime_sec = fst.st_mtim.tv_sec;
    out_snap.mtime_nsec = fst.st_mtim.tv_nsec;
    out_snap.ctime_sec = fst.st_ctim.tv_sec;
    out_snap.ctime_nsec = fst.st_ctim.tv_nsec;
#endif
    out_snap.final_path = resolved;
    return AbiAdmissionError::Ok;
}

AbiAdmissionError hash_posix_fd(int fd, std::string& out_hex) noexcept {
    if (::lseek(fd, 0, SEEK_SET) != 0) {
        return AbiAdmissionError::OpenFailed;
    }
    EvpMdCtxPtr ctx(EVP_MD_CTX_new());
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
        return AbiAdmissionError::MetadataUnavailable;
    }
    std::array<uint8_t, 65536> buf{};
    for (;;) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return AbiAdmissionError::OpenFailed;
        }
        if (n == 0) {
            break;
        }
        if (EVP_DigestUpdate(ctx.get(), buf.data(), static_cast<size_t>(n)) != 1) {
            return AbiAdmissionError::MetadataUnavailable;
        }
    }
    std::array<uint8_t, 32> digest{};
    unsigned int out_len = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &out_len) != 1 || out_len != digest.size()) {
        return AbiAdmissionError::MetadataUnavailable;
    }
    out_hex = core::hex_encode(digest, false);
    return AbiAdmissionError::Ok;
}
#endif

} // namespace

AbiProviderAdmission::AbiProviderAdmission() = default;

AbiProviderAdmission::~AbiProviderAdmission() {
    close();
}

AbiProviderAdmission::AbiProviderAdmission(AbiProviderAdmission&&) noexcept = default;
AbiProviderAdmission& AbiProviderAdmission::operator=(AbiProviderAdmission&&) noexcept = default;

bool AbiProviderAdmission::is_open() const noexcept {
    return impl_ != nullptr && !impl_->files.empty();
}

void AbiProviderAdmission::close() noexcept {
    if (impl_) {
        impl_->close();
        impl_.reset();
    }
    canonical_root_.clear();
    client_path_.clear();
    image_ = AbiImageSpec{};
    files_hashed_ = 0;
}

AbiAdmissionError AbiProviderAdmission::open_default(
    std::string_view root_dir,
    int32_t bits,
    AbiProviderAdmission& out_admission) {
    return open(root_dir, bits, AbiMap::built_in_maps(), out_admission);
}

AbiAdmissionError AbiProviderAdmission::open(
    std::string_view root_dir,
    int32_t bits,
    const std::vector<AbiMap>& maps,
    AbiProviderAdmission& out_admission) {
    out_admission.close();
    if (root_dir.empty() || (bits != 32 && bits != 64) || maps.empty()) {
        return AbiAdmissionError::InvalidArgument;
    }

    auto impl = std::make_unique<Impl>();
    const auto names = provider_file_names(bits);

#if defined(_WIN32)
    std::error_code ec;
    std::filesystem::path abs_root = std::filesystem::absolute(std::filesystem::path(root_dir), ec);
    if (ec) {
        return AbiAdmissionError::InvalidArgument;
    }
    std::string root_str = abs_root.string();

    AbiAdmissionError open_err = AbiAdmissionError::Ok;
    HANDLE dir_h = open_win32_handle(root_str, true, open_err);
    if (dir_h == INVALID_HANDLE_VALUE) {
        return open_err;
    }
    Impl::Snapshot dir_snap;
    const AbiAdmissionError snap_err = inspect_win32_handle(dir_h, true, dir_snap);
    if (snap_err != AbiAdmissionError::Ok) {
        CloseHandle(dir_h);
        return snap_err;
    }
    if (!core::ascii_iequals(dir_snap.final_path, root_str)) {
        CloseHandle(dir_h);
        return AbiAdmissionError::PathEscapeRejected;
    }
    impl->dirs.push_back(Impl::HeldHandle{dir_h, "", dir_snap.final_path, "", dir_snap, true});
    const std::string canonical_root = dir_snap.final_path;

    for (const auto& name : names) {
        const std::string file_path = (std::filesystem::path(canonical_root) / name).string();
        HANDLE fh = open_win32_handle(file_path, false, open_err);
        if (fh == INVALID_HANDLE_VALUE) {
            return open_err;
        }
        Impl::Snapshot before;
        AbiAdmissionError err = inspect_win32_handle(fh, false, before);
        if (err != AbiAdmissionError::Ok) {
            CloseHandle(fh);
            return err;
        }
        if (!core::ascii_iequals(before.final_path, file_path) ||
            !is_path_within_root(canonical_root, before.final_path)) {
            CloseHandle(fh);
            return AbiAdmissionError::PathEscapeRejected;
        }
        std::string hash;
        err = hash_win32_handle(fh, hash);
        if (err != AbiAdmissionError::Ok) {
            CloseHandle(fh);
            return err;
        }
        Impl::Snapshot after;
        err = inspect_win32_handle(fh, false, after);
        if (err != AbiAdmissionError::Ok || !before.same(after)) {
            CloseHandle(fh);
            return AbiAdmissionError::FileChanged;
        }
        impl->files.push_back(Impl::HeldHandle{fh, name, before.final_path, std::move(hash), before, false});
    }
#else
    char resolved_root[PATH_MAX]{};
    std::string root_input(root_dir);
    if (!::realpath(root_input.c_str(), resolved_root)) {
        return AbiAdmissionError::OpenFailed;
    }
    int dir_fd = ::open(root_input.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir_fd < 0) {
        return errno == ELOOP ? AbiAdmissionError::SymlinkOrReparseRejected : AbiAdmissionError::OpenFailed;
    }
    Impl::Snapshot dir_snap;
    AbiAdmissionError dir_err = inspect_posix_fd(dir_fd, root_input, true, dir_snap);
    if (dir_err != AbiAdmissionError::Ok) {
        ::close(dir_fd);
        return dir_err;
    }
    const std::string canonical_root = resolved_root;
    if (dir_snap.final_path != canonical_root) {
        ::close(dir_fd);
        return AbiAdmissionError::PathEscapeRejected;
    }
    impl->dirs.push_back(Impl::HeldHandle{dir_fd, "", canonical_root, "", dir_snap, true});

    for (const auto& name : names) {
        const std::string file_path = canonical_root + "/" + name;
        int fd = ::openat(dir_fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            return (errno == ELOOP || errno == ENOTDIR)
                ? AbiAdmissionError::SymlinkOrReparseRejected
                : AbiAdmissionError::OpenFailed;
        }
        Impl::Snapshot before;
        AbiAdmissionError err = inspect_posix_fd(fd, file_path, false, before);
        if (err != AbiAdmissionError::Ok) {
            ::close(fd);
            return err;
        }
        if (!is_path_within_root(canonical_root, before.final_path) || before.final_path != file_path) {
            ::close(fd);
            return AbiAdmissionError::PathEscapeRejected;
        }
        std::string hash;
        err = hash_posix_fd(fd, hash);
        if (err != AbiAdmissionError::Ok) {
            ::close(fd);
            return err;
        }
        Impl::Snapshot after;
        err = inspect_posix_fd(fd, file_path, false, after);
        if (err != AbiAdmissionError::Ok || !before.same(after)) {
            ::close(fd);
            return AbiAdmissionError::FileChanged;
        }
        impl->files.push_back(Impl::HeldHandle{fd, name, before.final_path, std::move(hash), before, false});
    }
#endif

    // Find the unique map where all 3 files match their pinned SHA-256 hashes.
    const AbiMap* matched_map = nullptr;
    size_t match_count = 0;
    for (const auto& map : maps) {
        bool all_match = true;
        for (const auto& held : impl->files) {
            auto it = map.files.find(held.name);
            if (it == map.files.end() || it->second != held.sha256) {
                all_match = false;
                break;
            }
        }
        if (all_match) {
            matched_map = &map;
            ++match_count;
        }
    }
    if (match_count != 1 || matched_map == nullptr) {
        return AbiAdmissionError::NotPinned;
    }

    const std::string& client_hash = impl->files[0].sha256;
    const AbiImageSpec* matched_image = nullptr;
    size_t image_matches = 0;
    for (const auto& img : matched_map->images) {
        if (img.bits == bits && img.sha256 == client_hash) {
            matched_image = &img;
            ++image_matches;
        }
    }
    if (image_matches != 1 || matched_image == nullptr) {
        return AbiAdmissionError::NotPinned;
    }

    out_admission.canonical_root_ = canonical_root;
    out_admission.client_path_ = impl->files[0].path;
    out_admission.image_ = *matched_image;
    out_admission.files_hashed_ = impl->files.size();
    out_admission.impl_ = std::move(impl);

    const AbiAdmissionError stability = out_admission.validate_stable_files();
    if (stability != AbiAdmissionError::Ok) {
        out_admission.close();
        return stability;
    }
    return AbiAdmissionError::Ok;
}

AbiAdmissionError AbiProviderAdmission::validate_stable_files() const noexcept {
    if (!impl_ || impl_->files.empty()) {
        return AbiAdmissionError::InvalidArgument;
    }
#if defined(_WIN32)
    for (const auto& d : impl_->dirs) {
        AbiAdmissionError err = AbiAdmissionError::Ok;
        HANDLE cur = open_win32_handle(d.path, true, err);
        if (cur == INVALID_HANDLE_VALUE) {
            return err;
        }
        Impl::Snapshot s1, s2;
        err = inspect_win32_handle(d.handle, true, s1);
        const AbiAdmissionError err2 = inspect_win32_handle(cur, true, s2);
        CloseHandle(cur);
        if (err != AbiAdmissionError::Ok) return err;
        if (err2 != AbiAdmissionError::Ok) return err2;
        if (!d.snapshot.same_object(s1) || !d.snapshot.same_object(s2)) {
            return AbiAdmissionError::FileChanged;
        }
    }
    for (const auto& f : impl_->files) {
        AbiAdmissionError err = AbiAdmissionError::Ok;
        HANDLE cur = open_win32_handle(f.path, false, err);
        if (cur == INVALID_HANDLE_VALUE) {
            return err;
        }
        Impl::Snapshot s1, s2;
        err = inspect_win32_handle(f.handle, false, s1);
        const AbiAdmissionError err2 = inspect_win32_handle(cur, false, s2);
        CloseHandle(cur);
        if (err != AbiAdmissionError::Ok) return err;
        if (err2 != AbiAdmissionError::Ok) return err2;
        if (!f.snapshot.same(s1) || !f.snapshot.same(s2)) {
            return AbiAdmissionError::FileChanged;
        }
    }
    return AbiAdmissionError::Ok;
#else
    for (const auto& d : impl_->dirs) {
        int cur = ::open(d.path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (cur < 0) {
            return errno == ELOOP ? AbiAdmissionError::SymlinkOrReparseRejected : AbiAdmissionError::OpenFailed;
        }
        Impl::Snapshot s1, s2;
        const AbiAdmissionError err1 = inspect_posix_fd(d.fd, d.path, true, s1);
        const AbiAdmissionError err2 = inspect_posix_fd(cur, d.path, true, s2);
        ::close(cur);
        if (err1 != AbiAdmissionError::Ok) return err1;
        if (err2 != AbiAdmissionError::Ok) return err2;
        if (!d.snapshot.same_object(s1) || !d.snapshot.same_object(s2)) {
            return AbiAdmissionError::FileChanged;
        }
    }
    for (const auto& f : impl_->files) {
        int cur = ::open(f.path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (cur < 0) {
            return errno == ELOOP ? AbiAdmissionError::SymlinkOrReparseRejected : AbiAdmissionError::OpenFailed;
        }
        Impl::Snapshot s1, s2;
        const AbiAdmissionError err1 = inspect_posix_fd(f.fd, f.path, false, s1);
        const AbiAdmissionError err2 = inspect_posix_fd(cur, f.path, false, s2);
        ::close(cur);
        if (err1 != AbiAdmissionError::Ok) return err1;
        if (err2 != AbiAdmissionError::Ok) return err2;
        if (!f.snapshot.same(s1) || !f.snapshot.same(s2)) {
            return AbiAdmissionError::FileChanged;
        }
    }
    return AbiAdmissionError::Ok;
#endif
}

bool AbiProviderAdmission::matches_loaded_modules(uintptr_t client_module_base) const noexcept {
    if (validate_stable_files() != AbiAdmissionError::Ok) {
        return false;
    }
#if defined(_WIN32)
    for (const auto& f : impl_->files) {
        const std::wstring wname = utf8_to_wide(f.name);
        HMODULE mod = GetModuleHandleW(wname.c_str());
        if (mod == nullptr) {
            return false;
        }
        if (f.path == client_path_ && reinterpret_cast<uintptr_t>(mod) != client_module_base) {
            return false;
        }
        std::wstring path_buf(32768, L'\0');
        DWORD len = GetModuleFileNameW(mod, path_buf.data(), static_cast<DWORD>(path_buf.size()));
        if (len == 0 || len >= path_buf.size()) {
            return false;
        }
        path_buf.resize(len);
        std::error_code ec;
        auto mod_canon = std::filesystem::weakly_canonical(std::filesystem::path(path_buf), ec);
        const std::string mod_path = ec ? wide_to_utf8(path_buf) : mod_canon.string();
        if (!core::ascii_iequals(mod_path, f.path)) {
            return false;
        }
    }
    return validate_stable_files() == AbiAdmissionError::Ok;
#else
    (void)client_module_base;
    return true;
#endif
}

AbiBindResult AbiProviderAdmission::verify_vtable_method(
    uintptr_t module_base,
    const void* instance,
    std::string_view class_name,
    int32_t slot) const noexcept {
    return AbiAdmission::verify_vtable_method_in_image(image_, module_base, instance, class_name, slot);
}

AbiBindResult AbiAdmission::verify_vtable_method_in_image(
    const AbiImageSpec& image,
    uintptr_t module_base,
    const void* instance,
    std::string_view class_name,
    int32_t slot) noexcept {
    AbiBindResult res;
    const AbiTableSpec* table = image.find_table(class_name);
    if (!table) {
        res.error = AbiAdmissionError::UnknownClassOrSlot;
        res.setup_hresult = kSetupExceptionPrefix | 0x01u;
        return res;
    }
    const AbiMethodSpec* method = table->find_method(slot);
    if (!method || slot < 0) {
        res.error = AbiAdmissionError::UnknownClassOrSlot;
        res.setup_hresult = kSetupExceptionPrefix | 0x02u;
        return res;
    }
    const uint32_t clamped_slot = (slot >= 0 && slot <= 255) ? static_cast<uint32_t>(slot) : 255u;
    if (instance == nullptr || module_base == 0) {
        res.error = AbiAdmissionError::TableMismatch;
        res.setup_hresult = kSetupExceptionPrefix | 0x100u | clamped_slot;
        return res;
    }

    uintptr_t vtable_ptr = 0;
    std::memcpy(&vtable_ptr, instance, sizeof(vtable_ptr));
    const uintptr_t expected_vtable = module_base + static_cast<uintptr_t>(table->vtable_rva);
    res.table_matches = (vtable_ptr == expected_vtable);
    if (!res.table_matches) {
        res.error = AbiAdmissionError::TableMismatch;
        res.setup_hresult = kSetupExceptionPrefix | 0x100u | clamped_slot;
        return res;
    }

    uintptr_t slot_target = 0;
    const auto* vtable_entries = reinterpret_cast<const uint8_t*>(vtable_ptr);
    std::memcpy(&slot_target, vtable_entries + static_cast<size_t>(slot) * sizeof(uintptr_t), sizeof(slot_target));
    const uintptr_t expected_target = module_base + static_cast<uintptr_t>(method->rva);
    res.target_address = slot_target;
    res.method_matches = (slot_target == expected_target);
    if (!res.method_matches) {
        res.error = AbiAdmissionError::MethodMismatch;
        res.setup_hresult = kSetupExceptionPrefix | 0x200u | clamped_slot;
        return res;
    }
    res.error = AbiAdmissionError::Ok;
    return res;
}

AbiAdmissionError AbiAdmission::compute_file_sha256(
    std::string_view path,
    std::string& out_hex_lower) noexcept {
    out_hex_lower.clear();
    if (path.empty()) {
        return AbiAdmissionError::InvalidArgument;
    }
#if defined(_WIN32)
    AbiAdmissionError err = AbiAdmissionError::Ok;
    HANDLE h = open_win32_handle(std::string(path), false, err);
    if (h == INVALID_HANDLE_VALUE) {
        return err;
    }
    FileSnapshot snap;
    err = inspect_win32_handle(h, false, snap);
    if (err == AbiAdmissionError::Ok) {
        err = hash_win32_handle(h, out_hex_lower);
    }
    CloseHandle(h);
    return err;
#else
    std::string p(path);
    int fd = ::open(p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return errno == ELOOP ? AbiAdmissionError::SymlinkOrReparseRejected : AbiAdmissionError::OpenFailed;
    }
    FileSnapshot snap;
    AbiAdmissionError err = inspect_posix_fd(fd, p, false, snap);
    if (err == AbiAdmissionError::Ok) {
        err = hash_posix_fd(fd, out_hex_lower);
    }
    ::close(fd);
    return err;
#endif
}

AbiAdmissionError AbiAdmission::verify_pinned_file(
    std::string_view file_path,
    std::string_view expected_sha256_hex,
    std::string_view allowed_root) noexcept {
    if (file_path.empty() || !is_valid_sha256_hex(expected_sha256_hex)) {
        return AbiAdmissionError::InvalidArgument;
    }

#if defined(_WIN32)
    std::string canonical_file;
    {
        AbiAdmissionError err = AbiAdmissionError::Ok;
        HANDLE h = open_win32_handle(std::string(file_path), false, err);
        if (h == INVALID_HANDLE_VALUE) return err;
        FileSnapshot snap;
        err = inspect_win32_handle(h, false, snap);
        if (err != AbiAdmissionError::Ok) {
            CloseHandle(h);
            return err;
        }
        canonical_file = snap.final_path;
        if (!allowed_root.empty()) {
            std::error_code ec;
            auto canon_root = std::filesystem::weakly_canonical(std::filesystem::path(allowed_root), ec);
            if (ec || !is_path_within_root(canon_root.string(), canonical_file)) {
                CloseHandle(h);
                return AbiAdmissionError::PathEscapeRejected;
            }
        }
        std::string actual_hash;
        err = hash_win32_handle(h, actual_hash);
        CloseHandle(h);
        if (err != AbiAdmissionError::Ok) return err;
        return core::ascii_iequals(actual_hash, expected_sha256_hex)
            ? AbiAdmissionError::Ok
            : AbiAdmissionError::NotPinned;
    }
#else
    std::string path_str(file_path);
    int fd = ::open(path_str.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return errno == ELOOP ? AbiAdmissionError::SymlinkOrReparseRejected : AbiAdmissionError::OpenFailed;
    }
    FileSnapshot snap;
    AbiAdmissionError err = inspect_posix_fd(fd, path_str, false, snap);
    if (err != AbiAdmissionError::Ok) {
        ::close(fd);
        return err;
    }
    if (!allowed_root.empty()) {
        char root_resolved[PATH_MAX]{};
        std::string root_str(allowed_root);
        if (!::realpath(root_str.c_str(), root_resolved)) {
            ::close(fd);
            return AbiAdmissionError::PathEscapeRejected;
        }
        if (!is_path_within_root(root_resolved, snap.final_path)) {
            ::close(fd);
            return AbiAdmissionError::PathEscapeRejected;
        }
    }
    std::string actual_hash;
    err = hash_posix_fd(fd, actual_hash);
    ::close(fd);
    if (err != AbiAdmissionError::Ok) {
        return err;
    }
    return core::ascii_iequals(actual_hash, expected_sha256_hex)
        ? AbiAdmissionError::Ok
        : AbiAdmissionError::NotPinned;
#endif
}

} // namespace readysteam::game_integration
