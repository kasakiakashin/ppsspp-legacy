// C interface of iroh-ppsspp-ffi (src/lib.rs): PPSSPP's ad hoc P2P tunnel over iroh.
//
// Every function returns at once: the networking runs on the library's own threads (tokio), and
// what happens comes back through iroh_ppsspp_poll_event and iroh_ppsspp_get_status. All of them may
// be called from any thread.

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IROH_PPSSPP_MAX_PEERS 16

// IrohPpssppStatus.state
#define IROH_PPSSPP_STATE_IDLE 0
#define IROH_PPSSPP_STATE_STARTING 1    // Host: starting the endpoint and reaching a relay.
#define IROH_PPSSPP_STATE_WAITING 2     // Host: the room is open (the ticket is out), no client yet.
#define IROH_PPSSPP_STATE_CONNECTING 3  // Client: dialing the room.
#define IROH_PPSSPP_STATE_CONNECTED 4   // See the peers for the paths.
#define IROH_PPSSPP_STATE_ERROR 5

// IrohPpssppStatus.role
#define IROH_PPSSPP_ROLE_NONE 0
#define IROH_PPSSPP_ROLE_HOST 1
#define IROH_PPSSPP_ROLE_CLIENT 2

// Event types, with their text:
#define IROH_PPSSPP_EV_TICKET 1        // The room's ticket.
#define IROH_PPSSPP_EV_CONNECTED 2     // "slot\tdirect|relay\tvirtual IP" (a client's IP is its own).
#define IROH_PPSSPP_EV_DISCONNECTED 3  // "slot\tvirtual IP"
#define IROH_PPSSPP_EV_ERROR 4         // A message for the user.
#define IROH_PPSSPP_EV_PATH 5          // "slot\tdirect|relay": a peer's path changed.

typedef struct IrohPpssppPeer {
	int32_t slot;     // 0 is the host, the clients are 1 and up (virtual IP 10.254.0.slot+1).
	int32_t direct;   // 1 for a direct UDP path, 0 through an iroh relay.
	int32_t ping_ms;  // Round trip of the last PING over the tunnel, -1 before the first.
	int32_t rtt_ms;   // QUIC's estimate for the path in use, -1 if unknown.
} IrohPpssppPeer;

typedef struct IrohPpssppStatus {
	int32_t state;
	int32_t role;
	int32_t my_slot;  // -1 until known.
	int32_t peer_count;
	IrohPpssppPeer peers[IROH_PPSSPP_MAX_PEERS];
} IrohPpssppStatus;

// Opens a room: binds an endpoint (iroh's default relays and discovery) and accepts clients. Ends any
// session before. The ticket arrives as IROH_PPSSPP_EV_TICKET.
int32_t iroh_ppsspp_host(void);
// Joins a room. ticket is text that contains one (pasted with other text or line breaks is fine).
// Returns 0, or -1 without a valid ticket. Ends any session before.
int32_t iroh_ppsspp_join(const char *ticket);
// Returns 1 if text contains a valid ticket.
int32_t iroh_ppsspp_ticket_is_valid(const char *text);
// Ends the session.
void iroh_ppsspp_stop(void);

// Takes the oldest event: returns 1 with its type and text (cut to cap - 1 bytes, always
// terminated), or 0 if there's none.
int32_t iroh_ppsspp_poll_event(int32_t *type, char *buf, size_t cap);
void iroh_ppsspp_get_status(IrohPpssppStatus *out);

// A short text sent to every connected peer, now and whenever it changes.
void iroh_ppsspp_set_local_info(const char *text);
// What the peer at index (in the status' peers) last sent. Returns its length (it's cut to fit cap),
// or -1 if there's no such peer.
int32_t iroh_ppsspp_peer_info(int32_t index, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
