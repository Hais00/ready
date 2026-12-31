// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_STEAM_TYPES_H
#define READY_STEAM_TYPES_H

#include <ReadySteam/ReadySteamVersion.h>

#ifndef __cplusplus
#  include <stdbool.h>
#endif
#include <stddef.h>
#include <stdint.h>

RS_EXTERN_C_BEGIN

/* Opaque handles (nullability qualified at each parameter/field site) */
struct rs_runtime_s;
struct rs_session_s;
typedef struct rs_runtime_s *rs_runtime_t;
typedef struct rs_session_s *rs_session_t;

RS_ASSUME_NONNULL_BEGIN

typedef uint64_t rs_request_id_t;
typedef uint64_t rs_steam_id_t;
typedef uint32_t rs_app_id_t;

#define RS_REQUEST_ID_INVALID ((rs_request_id_t)0)
#define RS_STEAM_ID_INVALID ((rs_steam_id_t)0)
#define RS_APP_ID_INVALID ((rs_app_id_t)0)

#define RS_MAX_LIBRARY_ITEMS 20000u
#define RS_MAX_FRIENDS_ITEMS 20000u
#define RS_MAX_ACHIEVEMENTS_ITEMS 20000u
#define RS_MAX_CLOUD_FILE_BYTES 100000000u
#define RS_MAX_CHAT_TEXT_BYTES 4096u

/* Versioned struct header */
typedef struct rs_struct_header_s {
    uint32_t struct_size;
    uint32_t abi_version;
} rs_struct_header_t;

RS_STATIC_ASSERT(sizeof(rs_struct_header_t) == 8, "rs_struct_header_t must be 8 bytes");

#define RS_STRUCT_HEADER_INIT(Type) \
    { (uint32_t)sizeof(Type), RS_ABI_VERSION }

/* Fixed-width error codes (never expose raw C enum in ABI fields/signatures) */
typedef int32_t rs_error_t;
RS_STATIC_ASSERT(sizeof(rs_error_t) == 4, "rs_error_t must be 4 bytes");

#define RS_OK                             ((rs_error_t)0)
#define RS_ERR_INVALID_ARG                ((rs_error_t)-1)
#define RS_ERR_ABI_MISMATCH               ((rs_error_t)-2)
#define RS_ERR_NOT_INITIALIZED            ((rs_error_t)-3)
#define RS_ERR_BUSY                       ((rs_error_t)-4)
#define RS_ERR_CANCELLED                  ((rs_error_t)-5)
#define RS_ERR_TIMEOUT                    ((rs_error_t)-6)
#define RS_ERR_NETWORK                    ((rs_error_t)-7)
#define RS_ERR_DISCONNECTED               ((rs_error_t)-8)
#define RS_ERR_NOT_ONLINE                 ((rs_error_t)-9)
#define RS_ERR_RATE_LIMITED               ((rs_error_t)-10)
#define RS_ERR_AUTH_REQUIRED              ((rs_error_t)-11)
#define RS_ERR_AUTH_FAILED                ((rs_error_t)-12)
#define RS_ERR_INVALID_GUARD_CODE         ((rs_error_t)-13)
#define RS_ERR_CREDENTIALS_REJECTED       ((rs_error_t)-14)
#define RS_ERR_REMOTE_KICK                ((rs_error_t)-15)
#define RS_ERR_NOT_AUTHORIZED             ((rs_error_t)-16)
#define RS_ERR_ACCOUNT_MISMATCH           ((rs_error_t)-17)
#define RS_ERR_PROFILE_ISOLATION          ((rs_error_t)-18)
#define RS_ERR_PROTOCOL                   ((rs_error_t)-19)
#define RS_ERR_CLOUD_CONFLICT             ((rs_error_t)-20)
#define RS_ERR_CLOUD_VERSION_CHANGED      ((rs_error_t)-21)
#define RS_ERR_CLOUD_INTEGRITY            ((rs_error_t)-22)
#define RS_ERR_CLOUD_TOO_LARGE            ((rs_error_t)-23)
#define RS_ERR_IO                         ((rs_error_t)-24)
#define RS_ERR_INTERNAL                   ((rs_error_t)-25)
#define RS_ERR_NOT_IMPLEMENTED            ((rs_error_t)-26)
#define RS_ERR_NOT_FOUND                  ((rs_error_t)-27)
#define RS_ERR_ALREADY_EXISTS             ((rs_error_t)-28)
#define RS_ERR_NOT_A_FRIEND               ((rs_error_t)-29)
#define RS_ERR_REQUEST_NO_LONGER_PENDING  ((rs_error_t)-30)
#define RS_ERR_INVITE_EXPIRED             ((rs_error_t)-31)
#define RS_ERR_GAME_JOIN_NOT_PUBLISHED    ((rs_error_t)-32)
#define RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED ((rs_error_t)-33)
#define RS_ERR_CHAT_SEND_REJECTED         ((rs_error_t)-34)

/* Failure sub-reason constants (fixed width) */
typedef uint32_t rs_failure_reason_t;
RS_STATIC_ASSERT(sizeof(rs_failure_reason_t) == 4, "rs_failure_reason_t must be 4 bytes");

#define RS_FAIL_REASON_NONE             ((rs_failure_reason_t)0)
#define RS_FAIL_REASON_UM_RESULT        ((rs_failure_reason_t)1)
#define RS_FAIL_REASON_UM_JOB_FAILED    ((rs_failure_reason_t)2)
#define RS_FAIL_REASON_UM_TIMEOUT       ((rs_failure_reason_t)3)
#define RS_FAIL_REASON_UM_JOB_CANCELLED ((rs_failure_reason_t)4)

/* Detailed bounded result info (never carries raw secret or exception text) */
typedef struct rs_result_info_s {
    rs_error_t error;
    uint32_t steam_eresult;
    rs_failure_reason_t reason_enum;
    uint32_t retry_after_sec;
    char detail_code[64];
} rs_result_info_t;

RS_STATIC_ASSERT(sizeof(rs_result_info_t) == 80, "rs_result_info_t must be 80 bytes");

/* Connection state */
typedef uint32_t rs_connection_state_t;
RS_STATIC_ASSERT(sizeof(rs_connection_state_t) == 4, "rs_connection_state_t must be 4 bytes");

#define RS_CONN_OFFLINE                ((rs_connection_state_t)0)
#define RS_CONN_CONNECTING             ((rs_connection_state_t)1)
#define RS_CONN_AUTHENTICATING         ((rs_connection_state_t)2)
#define RS_CONN_ONLINE                 ((rs_connection_state_t)3)
#define RS_CONN_RECONNECTING           ((rs_connection_state_t)4)
#define RS_CONN_AUTHORIZATION_REQUIRED ((rs_connection_state_t)5)
#define RS_CONN_LOGGED_OUT             ((rs_connection_state_t)6)

/* Connection result context */
typedef uint32_t rs_conn_result_context_t;
RS_STATIC_ASSERT(sizeof(rs_conn_result_context_t) == 4, "rs_conn_result_context_t must be 4 bytes");

#define RS_CONN_CTX_NONE              ((rs_conn_result_context_t)0)
#define RS_CONN_CTX_LOGGED_OFF        ((rs_conn_result_context_t)1)
#define RS_CONN_CTX_LOGON_RESPONSE    ((rs_conn_result_context_t)2)
#define RS_CONN_CTX_TRANSPORT_CLEANUP ((rs_conn_result_context_t)3)
#define RS_CONN_CTX_TRANSPORT_CONNECT ((rs_conn_result_context_t)4)
#define RS_CONN_CTX_LOGON_START       ((rs_conn_result_context_t)5)

/* Authentication method */
typedef uint32_t rs_auth_method_t;
RS_STATIC_ASSERT(sizeof(rs_auth_method_t) == 4, "rs_auth_method_t must be 4 bytes");

#define RS_AUTH_METHOD_QR       ((rs_auth_method_t)0)
#define RS_AUTH_METHOD_PASSWORD ((rs_auth_method_t)1)

/* Steam Guard challenge method */
typedef uint32_t rs_guard_method_t;
RS_STATIC_ASSERT(sizeof(rs_guard_method_t) == 4, "rs_guard_method_t must be 4 bytes");

#define RS_GUARD_DEVICE_CODE         ((rs_guard_method_t)0)
#define RS_GUARD_EMAIL_CODE          ((rs_guard_method_t)1)
#define RS_GUARD_DEVICE_CONFIRMATION ((rs_guard_method_t)2)

/* Steam persona state (matches EPersonaState 0..7) */
typedef uint32_t rs_persona_state_t;
RS_STATIC_ASSERT(sizeof(rs_persona_state_t) == 4, "rs_persona_state_t must be 4 bytes");

#define RS_PERSONA_OFFLINE          ((rs_persona_state_t)0)
#define RS_PERSONA_ONLINE           ((rs_persona_state_t)1)
#define RS_PERSONA_BUSY             ((rs_persona_state_t)2)
#define RS_PERSONA_AWAY             ((rs_persona_state_t)3)
#define RS_PERSONA_SNOOZE           ((rs_persona_state_t)4)
#define RS_PERSONA_LOOKING_TO_TRADE ((rs_persona_state_t)5)
#define RS_PERSONA_LOOKING_TO_PLAY  ((rs_persona_state_t)6)
#define RS_PERSONA_INVISIBLE        ((rs_persona_state_t)7)

/* Friend relationship (matches EFriendRelationship 0..7) */
typedef uint32_t rs_friend_relationship_t;
RS_STATIC_ASSERT(sizeof(rs_friend_relationship_t) == 4, "rs_friend_relationship_t must be 4 bytes");

#define RS_FRIEND_REL_NONE              ((rs_friend_relationship_t)0)
#define RS_FRIEND_REL_BLOCKED           ((rs_friend_relationship_t)1)
#define RS_FRIEND_REL_REQUEST_RECIPIENT ((rs_friend_relationship_t)2)
#define RS_FRIEND_REL_FRIEND            ((rs_friend_relationship_t)3)
#define RS_FRIEND_REL_REQUEST_INITIATOR ((rs_friend_relationship_t)4)
#define RS_FRIEND_REL_IGNORED           ((rs_friend_relationship_t)5)
#define RS_FRIEND_REL_IGNORED_FRIEND    ((rs_friend_relationship_t)6)
#define RS_FRIEND_REL_SUGGESTED_FRIEND  ((rs_friend_relationship_t)7)

/* Friend mutation action */
typedef uint32_t rs_friend_action_t;
RS_STATIC_ASSERT(sizeof(rs_friend_action_t) == 4, "rs_friend_action_t must be 4 bytes");

#define RS_FRIEND_ACTION_ADD             ((rs_friend_action_t)1)
#define RS_FRIEND_ACTION_REMOVE          ((rs_friend_action_t)2)
#define RS_FRIEND_ACTION_BLOCK           ((rs_friend_action_t)3)
#define RS_FRIEND_ACTION_UNBLOCK         ((rs_friend_action_t)4)
#define RS_FRIEND_ACTION_ACCEPT_REQUEST  ((rs_friend_action_t)5)
#define RS_FRIEND_ACTION_DECLINE_REQUEST ((rs_friend_action_t)6)

/* Privacy visibility level */
typedef uint32_t rs_privacy_level_t;
RS_STATIC_ASSERT(sizeof(rs_privacy_level_t) == 4, "rs_privacy_level_t must be 4 bytes");

#define RS_PRIVACY_UNKNOWN      ((rs_privacy_level_t)0)
#define RS_PRIVACY_PUBLIC       ((rs_privacy_level_t)1)
#define RS_PRIVACY_FRIENDS_ONLY ((rs_privacy_level_t)2)
#define RS_PRIVACY_PRIVATE      ((rs_privacy_level_t)3)

/* Chat message delivery state */
typedef uint32_t rs_chat_msg_state_t;
RS_STATIC_ASSERT(sizeof(rs_chat_msg_state_t) == 4, "rs_chat_msg_state_t must be 4 bytes");

#define RS_CHAT_STATE_SERVER_CONFIRMED ((rs_chat_msg_state_t)0)
#define RS_CHAT_STATE_SENDING          ((rs_chat_msg_state_t)1)
#define RS_CHAT_STATE_UNCONFIRMED      ((rs_chat_msg_state_t)2)
#define RS_CHAT_STATE_FAILED           ((rs_chat_msg_state_t)3)

/* Invite kind */
typedef uint32_t rs_invite_kind_t;
RS_STATIC_ASSERT(sizeof(rs_invite_kind_t) == 4, "rs_invite_kind_t must be 4 bytes");

#define RS_INVITE_KIND_GAME  ((rs_invite_kind_t)0)
#define RS_INVITE_KIND_LOBBY ((rs_invite_kind_t)1)

/* Target OS platform */
typedef uint32_t rs_platform_t;
RS_STATIC_ASSERT(sizeof(rs_platform_t) == 4, "rs_platform_t must be 4 bytes");

#define RS_PLATFORM_UNKNOWN ((rs_platform_t)0)
#define RS_PLATFORM_WINDOWS ((rs_platform_t)1)
#define RS_PLATFORM_MACOS   ((rs_platform_t)2)
#define RS_PLATFORM_LINUX   ((rs_platform_t)3)

/* Platform bitmask values for rs_library_game_t::platforms_mask / rs_catalog_details_t::platforms_mask */
#define RS_PLATFORM_MASK_WINDOWS ((uint32_t)(1u << 1))
#define RS_PLATFORM_MASK_MACOS   ((uint32_t)(1u << 2))
#define RS_PLATFORM_MASK_LINUX   ((uint32_t)(1u << 3))

/* Target CPU architecture */
typedef uint32_t rs_arch_t;
RS_STATIC_ASSERT(sizeof(rs_arch_t) == 4, "rs_arch_t must be 4 bytes");

#define RS_ARCH_UNKNOWN ((rs_arch_t)0)
#define RS_ARCH_X86     ((rs_arch_t)1)
#define RS_ARCH_X86_64  ((rs_arch_t)2)
#define RS_ARCH_ARM64   ((rs_arch_t)3)
#define RS_ARCH_ARM64EC ((rs_arch_t)4)

/* Library item kind */
typedef uint32_t rs_library_kind_t;
RS_STATIC_ASSERT(sizeof(rs_library_kind_t) == 4, "rs_library_kind_t must be 4 bytes");

#define RS_LIBRARY_KIND_UNKNOWN     ((rs_library_kind_t)0)
#define RS_LIBRARY_KIND_GAME        ((rs_library_kind_t)1)
#define RS_LIBRARY_KIND_DEMO        ((rs_library_kind_t)2)
#define RS_LIBRARY_KIND_APPLICATION ((rs_library_kind_t)3)
#define RS_LIBRARY_KIND_DLC         ((rs_library_kind_t)4)
#define RS_LIBRARY_KIND_TOOL        ((rs_library_kind_t)5)
#define RS_LIBRARY_KIND_RUNTIME     ((rs_library_kind_t)6)
#define RS_LIBRARY_KIND_SUPPORT     ((rs_library_kind_t)7)

/* Transport mode */
typedef uint32_t rs_transport_mode_t;
RS_STATIC_ASSERT(sizeof(rs_transport_mode_t) == 4, "rs_transport_mode_t must be 4 bytes");

#define RS_TRANSPORT_DIRECT ((rs_transport_mode_t)0)
#define RS_TRANSPORT_IPC    ((rs_transport_mode_t)1)

/* Log severity */
typedef uint32_t rs_log_level_t;
RS_STATIC_ASSERT(sizeof(rs_log_level_t) == 4, "rs_log_level_t must be 4 bytes");

#define RS_LOG_NONE  ((rs_log_level_t)0)
#define RS_LOG_ERROR ((rs_log_level_t)1)
#define RS_LOG_WARN  ((rs_log_level_t)2)
#define RS_LOG_INFO  ((rs_log_level_t)3)
#define RS_LOG_DEBUG ((rs_log_level_t)4)

/* Diagnostic logging callback (never receives secrets, tokens, or credentials) */
typedef void (*rs_log_callback_t)(
    rs_log_level_t level,
    const char * RS_NONNULL subsystem,
    const char * RS_NONNULL message,
    void * RS_NULLABLE user_data);

/* Runtime configuration */
typedef struct rs_runtime_config_s {
    rs_struct_header_t header;
    const char * RS_NULLABLE data_root_path;
    const char * RS_NULLABLE device_friendly_name;
    rs_transport_mode_t transport_mode;
    rs_log_level_t log_level;
    rs_log_callback_t RS_NULLABLE log_callback;
    void * RS_NULLABLE log_user_data;
    uint32_t flags;
    uint32_t reserved;
} rs_runtime_config_t;

/* Session configuration */
typedef struct rs_session_config_s {
    rs_struct_header_t header;
    uint8_t profile_uuid[16];
    uint8_t generation_uuid[16];
    uint32_t login_id;
    uint32_t heartbeat_interval_sec;
    uint32_t request_timeout_sec;
    uint32_t flags;
    const char * RS_NULLABLE cache_dir_path;
    const char * RS_NULLABLE ipc_socket_path;
} rs_session_config_t;

/* Authentication & connection requests */
typedef struct rs_auth_qr_request_s {
    rs_struct_header_t header;
    const char * RS_NULLABLE device_friendly_name;
    bool persistent_session;
    uint8_t reserved[7];
} rs_auth_qr_request_t;

typedef struct rs_auth_credentials_request_s {
    rs_struct_header_t header;
    const char * RS_NONNULL username;
    const char * RS_NONNULL password;
    const char * RS_NULLABLE device_friendly_name;
    bool persistent_session;
    uint8_t reserved[7];
} rs_auth_credentials_request_t;

typedef struct rs_auth_guard_request_s {
    rs_struct_header_t header;
    const char * RS_NONNULL challenge_id;
    const char * RS_NONNULL code;
} rs_auth_guard_request_t;

typedef struct rs_connect_request_s {
    rs_struct_header_t header;
    const char * RS_NONNULL username;
    const char * RS_NONNULL refresh_token;
    uint32_t login_id;
    uint32_t flags;
} rs_connect_request_t;

/* Account & playing session */
typedef struct rs_account_info_s {
    rs_steam_id_t steam_id;
    rs_persona_state_t persona_state;
    uint32_t reserved;
    char account_name[128];
    char display_name[256];
} rs_account_info_t;

typedef struct rs_playing_session_s {
    bool playing_blocked;
    uint8_t reserved[3];
    rs_app_id_t playing_app_id;
} rs_playing_session_t;

RS_STATIC_ASSERT(sizeof(rs_playing_session_t) == 8, "rs_playing_session_t must be 8 bytes");

/* Friend entry */
typedef struct rs_friend_info_s {
    rs_steam_id_t steam_id;
    rs_persona_state_t persona_state;
    rs_friend_relationship_t relationship;
    rs_app_id_t game_app_id;
    char display_name[256];
    char game_name[256];
    char avatar_hash[41];
    uint8_t reserved[3];
} rs_friend_info_t;

/* Game or lobby invite */
typedef struct rs_game_invite_s {
    char invite_id[64];
    rs_steam_id_t friend_steam_id;
    rs_app_id_t app_id;
    rs_invite_kind_t kind;
    int64_t received_at_unix;
    uint64_t lobby_id;
    char connect_string[1025];
    uint8_t reserved[7];
} rs_game_invite_t;

/* Session snapshot (allocated by rs_session_get_snapshot; release with rs_session_snapshot_free) */
typedef struct rs_session_snapshot_s {
    rs_struct_header_t header;
    rs_connection_state_t connection_state;
    rs_conn_result_context_t result_context;
    uint32_t last_steam_eresult;
    uint32_t reserved0;
    uint64_t session_epoch;
    double retry_after_sec;
    bool has_account;
    bool has_playing_session;
    bool backend_session_ready;
    uint8_t reserved1[5];
    char reason[64];
    rs_account_info_t account;
    rs_playing_session_t playing_session;
    uint32_t friend_count;
    uint32_t invite_count;
    rs_friend_info_t * RS_NULLABLE friends;
    rs_game_invite_t * RS_NULLABLE invites;
} rs_session_snapshot_t;

/* Friends pagination */
typedef struct rs_friends_fetch_request_s {
    rs_struct_header_t header;
    uint32_t offset;
    uint32_t limit;
} rs_friends_fetch_request_t;

typedef struct rs_friends_snapshot_s {
    rs_struct_header_t header;
    uint32_t total_count;
    uint32_t offset;
    uint32_t next_offset;
    bool has_more;
    uint8_t reserved[3];
    uint32_t count;
    uint32_t reserved1;
    rs_friend_info_t * RS_NULLABLE friends;
} rs_friends_snapshot_t;

/* Launch & install planning */
typedef struct rs_launch_entry_s {
    const char * RS_NULLABLE executable;
    const char * RS_NULLABLE arguments;
    const char * RS_NULLABLE working_dir;
    const char * RS_NULLABLE launch_type;
    const char * RS_NULLABLE description;
    const char * RS_NULLABLE os_list;
    const char * RS_NULLABLE os_arch;
} rs_launch_entry_t;

typedef struct rs_selected_depot_s {
    uint32_t depot_id;
    uint32_t source_app_id;
    uint64_t manifest_id;
    uint64_t download_bytes;
    uint64_t installed_bytes;
} rs_selected_depot_t;

typedef struct rs_install_plan_request_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    rs_platform_t platform;
    const char * RS_NULLABLE branch;
    const char * RS_NULLABLE language;
    const char * RS_NULLABLE architecture;
} rs_install_plan_request_t;

typedef struct rs_install_plan_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    rs_platform_t platform;
    char branch[64];
    char language[32];
    char architecture[16];
    uint64_t download_bytes;
    uint64_t installed_bytes;
    uint64_t required_bytes;
    bool has_download_bytes;
    bool has_installed_bytes;
    bool has_required_bytes;
    bool verified;
    bool available;
    bool launch_metadata_available;
    uint8_t reserved[2];
    char status[32];
    char reason[64];
    char fingerprint_sha256[65];
    uint8_t reserved1[3];
    uint32_t depot_count;
    uint32_t launch_count;
    uint32_t reserved2;
    rs_selected_depot_t * RS_NULLABLE depots;
    rs_launch_entry_t * RS_NULLABLE launch_entries;
} rs_install_plan_t;

/* Direct-session content installation and verification. */
typedef uint32_t rs_content_install_mode_t;
enum {
    RS_CONTENT_INSTALL = 0,
    RS_CONTENT_UPDATE = 1,
    RS_CONTENT_VERIFY = 2,
    RS_CONTENT_IMPORT = 3,
    RS_CONTENT_RESOLVE_LAUNCH = 4,
    RS_CONTENT_INSPECT_UPDATE = 5,
};

typedef struct rs_content_install_request_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    rs_platform_t platform;
    rs_content_install_mode_t mode;
    uint64_t steam_id;
    uint64_t reserved_bytes;
    uint64_t target_device;
    uint64_t target_inode;
    const char * RS_NULLABLE target_volume_uuid;
    const char * RS_NULLABLE branch;
    const char * RS_NULLABLE language;
    const char * RS_NULLABLE architecture;
    const char * RS_NONNULL plan_fingerprint_sha256;
    const char * RS_NULLABLE previous_plan_fingerprint_sha256;
    const char * RS_NONNULL target_directory;
    const char * RS_NONNULL state_root;
    const char * RS_NONNULL job_uuid;
    const char * RS_NULLABLE variant_id;
} rs_content_install_request_t;

typedef struct rs_content_install_progress_s {
    rs_struct_header_t header;
    const char * RS_NONNULL phase;
    uint64_t bytes_completed;
    uint64_t bytes_total;
    uint64_t network_bytes_received;
} rs_content_install_progress_t;

/* Library enumeration */
typedef struct rs_library_fetch_request_s {
    rs_struct_header_t header;
    bool paged;
    bool include_free_sub;
    bool include_played_free_games;
    uint8_t reserved;
    uint32_t page_size;
    const char * RS_NULLABLE language;
} rs_library_fetch_request_t;

typedef struct rs_library_game_s {
    rs_app_id_t app_id;
    rs_library_kind_t library_kind;
    uint32_t platforms_mask;
    uint32_t last_played_unix;
    uint32_t playtime_minutes;
    bool license_package_member;
    bool license_membership_complete;
    bool owned_game_list_available;
    bool owned_game_listed;
    bool content_info_unavailable;
    bool description_unavailable;
    bool artwork_fallbacks_unverified;
    uint8_t reserved[5];
    const char * RS_NULLABLE title;
    const char * RS_NULLABLE short_description;
    const char * RS_NULLABLE description;
    const char * RS_NULLABLE release_date;
    const char * RS_NULLABLE store_url;
    const char * RS_NULLABLE icon_url;
    const char * RS_NULLABLE capsule_url;
    const char * RS_NULLABLE hero_url;
    const char * RS_NULLABLE banner_url;
    const char * RS_NULLABLE content_type;
    const char * RS_NULLABLE classification_source;
    const char * RS_NULLABLE membership_source;
    uint32_t developer_count;
    uint32_t publisher_count;
    uint32_t launch_count;
    uint32_t reserved1;
    const char * RS_NONNULL * RS_NULLABLE developers;
    const char * RS_NONNULL * RS_NULLABLE publishers;
    rs_launch_entry_t * RS_NULLABLE launch_entries;
    rs_install_plan_t * RS_NULLABLE windows_size_overview;
    rs_install_plan_t * RS_NULLABLE macos_size_overview;
} rs_library_game_t;

typedef struct rs_library_snapshot_s {
    rs_struct_header_t header;
    uint32_t total_games;
    uint32_t page_index;
    uint32_t game_count;
    bool is_final_page;
    bool license_membership_complete;
    uint8_t reserved[2];
    rs_library_game_t * RS_NULLABLE games;
} rs_library_snapshot_t;

/* Public catalog details */
typedef struct rs_catalog_details_request_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    bool bypass_cache;
    uint8_t reserved[3];
    const char * RS_NULLABLE language;
} rs_catalog_details_request_t;

typedef struct rs_catalog_details_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    rs_library_kind_t library_kind;
    uint32_t platforms_mask;
    uint32_t achievements_count;
    uint64_t windows_min_storage_bytes;
    uint64_t macos_min_storage_bytes;
    bool metadata_complete;
    bool content_info_unavailable;
    bool description_unavailable;
    bool client_cache_bypassed;
    uint8_t reserved[4];
    const char * RS_NULLABLE title;
    const char * RS_NULLABLE short_description;
    const char * RS_NULLABLE description;
    const char * RS_NULLABLE supported_languages;
    const char * RS_NULLABLE release_date;
    const char * RS_NULLABLE store_url;
    const char * RS_NULLABLE icon_url;
    const char * RS_NULLABLE capsule_url;
    const char * RS_NULLABLE hero_url;
    const char * RS_NULLABLE banner_url;
    const char * RS_NULLABLE content_type;
    uint32_t developer_count;
    uint32_t publisher_count;
    uint32_t genre_count;
    uint32_t category_count;
    const char * RS_NONNULL * RS_NULLABLE developers;
    const char * RS_NONNULL * RS_NULLABLE publishers;
    const char * RS_NONNULL * RS_NULLABLE genres;
    const char * RS_NONNULL * RS_NULLABLE categories;
} rs_catalog_details_t;

/* Game ownership / licensing authorization */
typedef struct rs_game_auth_request_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    uint32_t flags;
} rs_game_auth_request_t;

typedef struct rs_game_auth_result_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    uint32_t steam_eresult;
    rs_steam_id_t steam_id;
    bool authorized;
    bool ownership_ticket_received;
    bool app_matched;
    bool steam_id_present;
    bool backend_session_ready;
    uint8_t reserved[3];
    char ticket_sha256[65];
    char stage[32];
    uint8_t reserved1[7];
} rs_game_auth_result_t;

/* Social: privacy, presence, mutations, chat, rich presence, game join */
typedef struct rs_privacy_settings_s {
    rs_struct_header_t header;
    rs_privacy_level_t profile_privacy;
    rs_privacy_level_t game_details_privacy;
    rs_privacy_level_t playtime_privacy;
    bool profile_privacy_known;
    bool game_details_privacy_known;
    bool playtime_privacy_known;
    uint8_t reserved[1];
} rs_privacy_settings_t;

typedef struct rs_presence_details_s {
    rs_struct_header_t header;
    bool private_data_available;
    bool game_is_private;
    bool game_name_present;
    bool rich_presence_present;
    rs_persona_state_t persona_state;
    uint32_t persona_state_flags;
    int32_t game_os_type;
    uint64_t game_id;
} rs_presence_details_t;

typedef struct rs_social_mutation_result_s {
    rs_struct_header_t header;
    rs_friend_action_t action;
    uint32_t steam_eresult;
    rs_steam_id_t target_steam_id;
    bool server_acknowledged;
    bool request_sent;
    bool pending;
    uint8_t reserved[5];
    char status[64];
} rs_social_mutation_result_t;

typedef struct rs_chat_message_s {
    rs_steam_id_t friend_steam_id;
    rs_steam_id_t sender_steam_id;
    uint32_t timestamp_unix;
    uint32_t ordinal;
    rs_chat_msg_state_t state;
    bool outgoing;
    uint8_t reserved[3];
    char message_id[128];
    const char * RS_NONNULL text;
} rs_chat_message_t;

typedef struct rs_chat_history_s {
    rs_struct_header_t header;
    rs_steam_id_t peer_steam_id;
    bool has_more;
    uint8_t reserved[3];
    uint32_t count;
    rs_chat_message_t * RS_NULLABLE messages;
} rs_chat_history_t;

typedef struct rs_chat_send_request_s {
    rs_struct_header_t header;
    rs_steam_id_t peer_steam_id;
    const char * RS_NONNULL message_uuid;
    const char * RS_NONNULL text;
} rs_chat_send_request_t;

typedef struct rs_chat_send_result_s {
    rs_struct_header_t header;
    bool server_acknowledged;
    bool recipient_read;
    uint8_t reserved[6];
    char client_message_id[64];
    rs_chat_message_t message;
} rs_chat_send_result_t;

typedef struct rs_rich_presence_kv_s {
    const char * RS_NONNULL key;
    const char * RS_NONNULL value;
} rs_rich_presence_kv_t;

typedef struct rs_rich_presence_entry_s {
    rs_steam_id_t friend_steam_id;
    rs_app_id_t app_id;
    uint32_t kv_count;
    const rs_rich_presence_kv_t * RS_NULLABLE kvs;
} rs_rich_presence_entry_t;

typedef struct rs_game_join_state_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    bool join_available;
    bool response_pending;
    uint8_t reserved[2];
} rs_game_join_state_t;

typedef struct rs_prepare_join_result_s {
    rs_struct_header_t header;
    rs_game_invite_t invite;
    bool requires_explicit_launch;
    bool delivered_to_running_game;
    uint8_t reserved[6];
} rs_prepare_join_result_t;

/* Achievements */
typedef struct rs_achievements_request_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    uint32_t offset;
    uint32_t limit;
    bool refresh;
    uint8_t reserved[3];
    const char * RS_NULLABLE language;
} rs_achievements_request_t;

typedef struct rs_achievement_item_s {
    uint32_t key;
    uint32_t unlocked_at_unix;
    double progress;
    bool hidden;
    bool state_known;
    bool unlocked;
    bool has_unlocked_at;
    bool has_progress;
    uint8_t reserved[3];
    const char * RS_NONNULL internal_name;
    const char * RS_NONNULL name;
    const char * RS_NONNULL description;
    const char * RS_NULLABLE icon_url;
    const char * RS_NULLABLE locked_icon_url;
} rs_achievement_item_t;

typedef struct rs_achievements_page_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    uint32_t schema_hash;
    uint32_t schema_version;
    uint32_t total;
    uint32_t unlocked;
    uint32_t offset;
    uint32_t count;
    bool has_more;
    bool schema_matches_state;
    bool personal_state_complete;
    bool read_only;
    char language[32];
    uint8_t reserved[4];
    rs_achievement_item_t * RS_NULLABLE achievements;
} rs_achievements_page_t;

/* Steam Cloud */
typedef struct rs_cloud_file_info_s {
    uint32_t size_bytes;
    uint32_t reserved;
    int64_t modified_unix;
    const char * RS_NONNULL name;
    char sha1_hex[41];
    uint8_t reserved_pad[7];
} rs_cloud_file_info_t;

typedef struct rs_cloud_list_request_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    uint32_t offset;
    rs_steam_id_t expected_account; /* Zero uses the active online account. */
} rs_cloud_list_request_t;

typedef struct rs_cloud_list_result_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    uint32_t offset;
    uint32_t next_offset;
    bool has_more;
    uint8_t reserved[3];
    uint32_t count;
    uint32_t reserved1;
    rs_cloud_file_info_t * RS_NULLABLE files;
} rs_cloud_list_result_t;

typedef struct rs_cloud_download_request_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    uint32_t offset;
    const char * RS_NONNULL name;
    const char * RS_NONNULL expected_sha1_hex;
    const char * RS_NONNULL destination_path;
    rs_steam_id_t expected_account; /* Zero uses the active online account. */
} rs_cloud_download_request_t;

typedef struct rs_cloud_upload_request_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    uint32_t offset;
    const char * RS_NONNULL name;
    const char * RS_NONNULL expected_remote_sha1_hex;
    const char * RS_NONNULL source_path;
    const char * RS_NONNULL backup_path;
    rs_steam_id_t expected_account; /* Zero uses the active online account. */
} rs_cloud_upload_request_t;

typedef struct rs_cloud_transfer_result_s {
    rs_struct_header_t header;
    rs_app_id_t app_id;
    uint32_t bytes_transferred;
    bool identical_noop;
    uint8_t reserved[3];
    char new_sha1_hex[41];
    char status[32];
    uint8_t reserved_pad[3];
} rs_cloud_transfer_result_t;

RS_ASSUME_NONNULL_END
RS_EXTERN_C_END

#endif /* READY_STEAM_TYPES_H */
