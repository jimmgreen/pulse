#ifndef PULSE_NATIVE_MESSAGING_H
#define PULSE_NATIVE_MESSAGING_H
#include "abi.h"
#ifdef __cplusplus
extern "C" {
#endif

#define PULSE_MESSAGING_INTERFACE_NAME "pulse.messaging"
#define PULSE_MESSAGING_VERSION_1 1u
#define PULSE_MESSAGING_VERSION_2 2u
#define PULSE_MESSAGING_MAX_NAME_BYTES 64u
#define PULSE_MESSAGING_MAX_PAYLOAD_BYTES 65536u
#define PULSE_MESSAGING_MAX_SERVICES 16u
#define PULSE_MESSAGING_MAX_SUBSCRIPTIONS 32u
#define PULSE_MESSAGING_MAX_PENDING 16u

#pragma pack(push, 8)

typedef uint64_t PulseMessageRegistration;
typedef uint64_t PulseMessageSubscription;

/* All views are borrowed through the callback. sender_package comes from the
   host's package binding. name is the registered service or subscribed topic. */
typedef struct PulseMessage {
    uint32_t size, reserved;
    PulseStringView sender_package;
    PulseStringView name;
    PulseStringView payload;
} PulseMessage;

typedef PulseStatus (PULSE_CALL *PulseMessageReplyFn)(void* context, PulseStringView payload);
/* On success, write exactly one reply (possibly empty) before returning PULSE_OK.
   The host copies it immediately. Never retain reply or reply_context. */
typedef PulseStatus (PULSE_CALL *PulseMessageServiceFn)(void* user, const PulseMessage* request,
    PulseMessageReplyFn reply, void* reply_context);
typedef void (PULSE_CALL *PulseMessageEventFn)(void* user, const PulseMessage* event);

/* Experimental. Synchronous owner UI thread only. Registration is allowed during
   activation. Only active, different packages in the same owner window exchange
   messages. No package is started on demand. Callbacks must return promptly.
   Nested call/publish is rejected. Removal during a callback takes effect for
   all later callbacks. Session close removes every registration.

   Names and package IDs are case-sensitive ASCII [A-Za-z0-9._-], 1..64 bytes.
   An empty optional package filter matches any peer. Payloads and replies are
   UTF-8 without NUL, 0..65536 bytes. Handles belong to the registering session. */
typedef struct PulseMessagingV1 {
    uint32_t size, version;
    void* context;
    PulseStatus (PULSE_CALL *register_service)(void* context, PulseStringView service,
        PulseMessageServiceFn callback, void* user, PulseMessageRegistration* out_registration);
    PulseStatus (PULSE_CALL *unregister_service)(void* context, PulseMessageRegistration registration);
    /* Exactly one service must match, otherwise PULSE_ERROR_UNAVAILABLE.
       on_reply runs once, after a successful service callback has returned. */
    PulseStatus (PULSE_CALL *call)(void* context, PulseStringView target_package,
        PulseStringView service, PulseStringView payload, PulseMessageReplyFn on_reply, void* user);
    PulseStatus (PULSE_CALL *subscribe)(void* context, PulseStringView topic, PulseStringView sender_package,
        PulseMessageEventFn callback, void* user, PulseMessageSubscription* out_subscription);
    PulseStatus (PULSE_CALL *unsubscribe)(void* context, PulseMessageSubscription subscription);
    /* In registration order. Zero listeners is success. out_delivered is optional. */
    PulseStatus (PULSE_CALL *publish)(void* context, PulseStringView target_package,
        PulseStringView topic, PulseStringView payload, uint32_t* out_delivered);
} PulseMessagingV1;

typedef uint64_t PulseMessageRequest;
typedef struct PulseMessageServiceInfo {
    uint32_t size, reserved;
    PulseStringView package_id;
    PulseStringView name;
} PulseMessageServiceInfo;

/* All views expire on callback return. Return a failure to stop discovery. */
typedef PulseStatus (PULSE_CALL *PulseMessageDiscoverFn)(void* user, const PulseMessageServiceInfo* service);
typedef void (PULSE_CALL *PulseMessageResultFn)(void* user, PulseMessageRequest request,
    PulseStatus status, PulseStringView reply);

/* V2 preserves the V1 prefix and owner UI thread rules. */
typedef struct PulseMessagingV2 {
    uint32_t size, version;
    void* context;
    PulseStatus (PULSE_CALL *register_service)(void* context, PulseStringView service,
        PulseMessageServiceFn callback, void* user, PulseMessageRegistration* out_registration);
    PulseStatus (PULSE_CALL *unregister_service)(void* context, PulseMessageRegistration registration);
    PulseStatus (PULSE_CALL *call)(void* context, PulseStringView target_package,
        PulseStringView service, PulseStringView payload, PulseMessageReplyFn on_reply, void* user);
    PulseStatus (PULSE_CALL *subscribe)(void* context, PulseStringView topic, PulseStringView sender_package,
        PulseMessageEventFn callback, void* user, PulseMessageSubscription* out_subscription);
    PulseStatus (PULSE_CALL *unsubscribe)(void* context, PulseMessageSubscription subscription);
    PulseStatus (PULSE_CALL *publish)(void* context, PulseStringView target_package,
        PulseStringView topic, PulseStringView payload, uint32_t* out_delivered);
    /* Synchronous exact-match filters, empty means any. Visits active peers in
       registration order. No matches is success. Nested discovery is rejected. */
    PulseStatus (PULSE_CALL *discover)(void* context, PulseStringView target_package,
        PulseStringView service, PulseMessageDiscoverFn callback, void* user);
    /* Copies a request for exactly one current registration. Up to 16 requests
       per caller including a running service. Ambiguous, absent or full returns
       PULSE_ERROR_UNAVAILABLE immediately, with no callback. Accepted requests
       run FIFO on later UI turns, even when submitted inside another callback.
       The result runs once unless cancelled or the caller stops. Revoking,
       replacing or stopping the provider reports PULSE_ERROR_UNAVAILABLE.
       A failing result carries an empty reply. */
    PulseStatus (PULSE_CALL *call_async)(void* context, PulseStringView target_package,
        PulseStringView service, PulseStringView payload, PulseMessageResultFn callback,
        void* user, PulseMessageRequest* out_request);
    /* Caller only. Removes queued work or suppresses the result of a running
       service. A running service still completes. Too late once the result starts. */
    PulseStatus (PULSE_CALL *cancel)(void* context, PulseMessageRequest request);
} PulseMessagingV2;

#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
