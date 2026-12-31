// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_STEAM_EVENTS_H
#define READY_STEAM_EVENTS_H

#include <ReadySteam/ReadySteamTypes.h>

RS_EXTERN_C_BEGIN
RS_ASSUME_NONNULL_BEGIN

/* Unsolicited async event kinds (fixed width) */
typedef uint32_t rs_event_kind_t;
RS_STATIC_ASSERT(sizeof(rs_event_kind_t) == 4, "rs_event_kind_t must be 4 bytes");

#define RS_EVENT_STATE           ((rs_event_kind_t)1)
#define RS_EVENT_QR_CHALLENGE    ((rs_event_kind_t)2)
#define RS_EVENT_GUARD_CHALLENGE ((rs_event_kind_t)3)
#define RS_EVENT_CREDENTIALS     ((rs_event_kind_t)4)
#define RS_EVENT_PERSONA         ((rs_event_kind_t)5)
#define RS_EVENT_FRIENDS         ((rs_event_kind_t)6)
#define RS_EVENT_PLAYING_SESSION ((rs_event_kind_t)7)
#define RS_EVENT_CHAT_MESSAGE    ((rs_event_kind_t)8)
#define RS_EVENT_CHAT_TYPING     ((rs_event_kind_t)9)
#define RS_EVENT_GAME_INVITE     ((rs_event_kind_t)10)
#define RS_EVENT_RICH_PRESENCE   ((rs_event_kind_t)11)
#define RS_EVENT_HEARTBEAT       ((rs_event_kind_t)12)

typedef struct rs_state_event_s {
    rs_connection_state_t state;
    rs_conn_result_context_t result_context;
    uint32_t steam_eresult;
    bool invalidate_credentials;
    uint8_t reserved[3];
    double retry_after_sec;
    char reason[64];
} rs_state_event_t;

typedef struct rs_qr_challenge_event_s {
    rs_request_id_t request_id;
    const char * RS_NONNULL url;
} rs_qr_challenge_event_t;

typedef struct rs_guard_challenge_event_s {
    rs_request_id_t request_id;
    rs_guard_method_t method;
    bool previous_incorrect;
    /* [0] Steam-offered password methods, one bit per (1u << method).
     * [1] 1 only for the first QR remote interaction. This advisory event
     *     uses DEVICE_CONFIRMATION with an empty challenge_id and no methods.
     * [2] reserved. */
    uint8_t reserved[3];
    char challenge_id[64];
    char instructions[128];
} rs_guard_challenge_event_t;

/* Delivered once per newly minted credential set to owner for CredentialVault persistence. */
typedef struct rs_credentials_event_s {
    rs_request_id_t request_id;
    const char * RS_NONNULL username;
    const char * RS_NONNULL refresh_token;
} rs_credentials_event_t;

typedef struct rs_persona_event_s {
    rs_account_info_t account;
} rs_persona_event_t;

typedef struct rs_friends_event_s {
    bool changed;
    bool incremental;
    uint8_t reserved[2];
    uint32_t count;
    const rs_friend_info_t * RS_NULLABLE friends;
} rs_friends_event_t;

typedef struct rs_playing_session_event_s {
    rs_playing_session_t playing_session;
} rs_playing_session_event_t;

typedef struct rs_chat_message_event_s {
    rs_chat_message_t message;
} rs_chat_message_event_t;

typedef struct rs_chat_typing_event_s {
    rs_steam_id_t friend_steam_id;
} rs_chat_typing_event_t;

typedef struct rs_game_invite_event_s {
    rs_game_invite_t invite;
} rs_game_invite_event_t;

typedef struct rs_rich_presence_event_s {
    rs_rich_presence_entry_t entry;
} rs_rich_presence_event_t;

typedef struct rs_heartbeat_event_s {
    rs_connection_state_t state;
    uint32_t reserved;
    uint64_t sequence;
    uint64_t session_epoch;
} rs_heartbeat_event_t;

typedef struct rs_event_s {
    rs_struct_header_t header;
    rs_event_kind_t kind;
    uint32_t reserved;
    uint64_t sequence;
    uint64_t session_epoch;
    union {
        rs_state_event_t state;
        rs_qr_challenge_event_t qr_challenge;
        rs_guard_challenge_event_t guard_challenge;
        rs_credentials_event_t credentials;
        rs_persona_event_t persona;
        rs_friends_event_t friends;
        rs_playing_session_event_t playing_session;
        rs_chat_message_event_t chat_message;
        rs_chat_typing_event_t chat_typing;
        rs_game_invite_event_t game_invite;
        rs_rich_presence_event_t rich_presence;
        rs_heartbeat_event_t heartbeat;
    } data;
} rs_event_t;

/* Unsolicited session event callback. Pointer `event` is borrowed for the callback duration only. */
typedef void (*rs_event_callback_t)(
    const rs_event_t * RS_NONNULL event,
    void * RS_NULLABLE user_data);

/* Async request completion callbacks (borrowed pointers valid only for callback duration). */
typedef void (*rs_status_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    void * RS_NULLABLE ctx);

typedef void (*rs_auth_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_account_info_t * RS_NULLABLE account,
    void * RS_NULLABLE ctx);

typedef void (*rs_connect_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_account_info_t * RS_NULLABLE account,
    bool already_online,
    void * RS_NULLABLE ctx);

/* If rs_library_fetch_request_t::paged is true, invoked once per page until is_final_page == true or error. */
typedef void (*rs_library_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_library_snapshot_t * RS_NULLABLE snapshot,
    void * RS_NULLABLE ctx);

typedef void (*rs_catalog_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_catalog_details_t * RS_NULLABLE details,
    void * RS_NULLABLE ctx);

typedef void (*rs_game_auth_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_game_auth_result_t * RS_NULLABLE auth_result,
    void * RS_NULLABLE ctx);

typedef void (*rs_install_plan_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_install_plan_t * RS_NULLABLE plan,
    void * RS_NULLABLE ctx);

typedef void (*rs_friends_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_friends_snapshot_t * RS_NULLABLE friends,
    void * RS_NULLABLE ctx);

typedef void (*rs_social_mutation_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_social_mutation_result_t * RS_NULLABLE mutation,
    void * RS_NULLABLE ctx);

typedef void (*rs_privacy_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_privacy_settings_t * RS_NULLABLE privacy,
    void * RS_NULLABLE ctx);

typedef void (*rs_presence_details_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_presence_details_t * RS_NULLABLE details,
    void * RS_NULLABLE ctx);

typedef void (*rs_chat_history_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_chat_history_t * RS_NULLABLE history,
    void * RS_NULLABLE ctx);

typedef void (*rs_chat_send_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_chat_send_result_t * RS_NULLABLE send_result,
    void * RS_NULLABLE ctx);

typedef void (*rs_join_state_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_game_join_state_t * RS_NULLABLE join_state,
    void * RS_NULLABLE ctx);

typedef void (*rs_prepare_join_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_prepare_join_result_t * RS_NULLABLE join_result,
    void * RS_NULLABLE ctx);

typedef void (*rs_achievements_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_achievements_page_t * RS_NULLABLE page,
    void * RS_NULLABLE ctx);

typedef void (*rs_cloud_list_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_cloud_list_result_t * RS_NULLABLE list_result,
    void * RS_NULLABLE ctx);

typedef void (*rs_cloud_transfer_callback_t)(
    rs_request_id_t req_id,
    const rs_result_info_t * RS_NONNULL result,
    const rs_cloud_transfer_result_t * RS_NULLABLE transfer_result,
    void * RS_NULLABLE ctx);

RS_ASSUME_NONNULL_END
RS_EXTERN_C_END

#endif /* READY_STEAM_EVENTS_H */
