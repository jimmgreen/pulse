#ifndef PULSE_NATIVE_MESSAGING_H
#define PULSE_NATIVE_MESSAGING_H
#include "abi.h"
#ifdef __cplusplus
extern "C" {
#endif

#define PULSE_MESSAGING_INTERFACE_NAME "pulse.messaging"
#define PULSE_MESSAGING_VERSION_1 1u
#define PULSE_MESSAGING_MAX_NAME_BYTES 64u
#define PULSE_MESSAGING_MAX_PAYLOAD_BYTES 65536u
#define PULSE_MESSAGING_MAX_SERVICES 16u
#define PULSE_MESSAGING_MAX_SUBSCRIPTIONS 32u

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

#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
