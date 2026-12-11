// iroh-ppsspp-ffi: PPSSPP's ad hoc P2P tunnel over iroh, as a static C library.
//
// iroh gives every PPSSPP an endpoint addressed by its public key. Connections go direct over UDP
// when hole punching works and through iroh's public relays when it doesn't, and the endpoint finds
// its peers through the relays and Pkarr/DNS. The host's ticket (an iroh EndpointTicket) is all a
// client needs to join.
//
// The tunnel itself is a star: the host accepts any number of clients over QUIC (ALPN
// "ppsspp-adhoc/1"). Each client stream carries one TCP connection to one of the host's built-in
// servers: the ad hoc (adhocctl) server, the aemu_postoffice relay and the save sync server. Those
// servers already do the ad hoc work: the adhocctl server runs the groups and the peer lists, and the
// relay routes PDP/PTP packets by MAC, broadcasts (FF:FF:FF:FF:FF:FF) included, to every player. So
// a PSP packet from any client reaches every other one through the host, and nothing here has to
// know the ad hoc protocol.
//
// On a client, listeners on 127.0.0.1 stand in for the host's servers. On the host, a client's
// connections come from the loopback address 127.254.0.N for the client's virtual IP 10.254.0.N, so
// the ad hoc server tells the players apart.
//
// Every connection also has a control stream, in frames with a 4-byte big-endian length: HELLO (the
// client's slot), PING and PONG every 2 seconds (the ping shown in the UI), and INFO (a short text
// the app shares with its peers, see iroh_ppsspp_set_local_info).
//
// The C functions never block: tokio runs on its own threads, the state sits behind a mutex, and the
// app picks up what happened with iroh_ppsspp_poll_event.

use std::collections::VecDeque;
use std::ffi::{c_char, CStr};
use std::net::{Ipv4Addr, SocketAddr, SocketAddrV4};
use std::str::FromStr;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};

use iroh::endpoint::{presets, Connection, RecvStream, SendStream, VarInt};
use iroh::Endpoint;
use iroh_tickets::endpoint::EndpointTicket;
use iroh_tickets::Ticket;
use tokio::io::AsyncWriteExt;
use tokio::net::{TcpListener, TcpSocket, TcpStream};
use tokio::runtime::Runtime;
use tokio::sync::{mpsc, watch};
use tokio::task::{JoinHandle, JoinSet};

const ALPN: &[u8] = b"ppsspp-adhoc/1";

// The host's servers the tunnel carries, in this order: the ad hoc server (SERVER_PORT), the
// aemu_postoffice relay (AEMU_POSTOFFICE_PORT) and save sync (Core/SaveSync.cpp). A stream's first
// byte is the index plus one; 0 marks the control stream.
const PORTS: [u16; 3] = [27312, 27313, 27314];
const STREAM_CONTROL: u8 = 0;

const MSG_HELLO: u8 = 1;
const MSG_PING: u8 = 2;
const MSG_PONG: u8 = 3;
const MSG_INFO: u8 = 4;

const MAX_FRAME: usize = 64 * 1024;
const MAX_PEERS: usize = 16;
const PING_INTERVAL: Duration = Duration::from_secs(2);

// Keep in step with include/iroh_ppsspp.h.
const STATE_IDLE: i32 = 0;
const STATE_STARTING: i32 = 1;
const STATE_WAITING: i32 = 2;
const STATE_CONNECTING: i32 = 3;
const STATE_CONNECTED: i32 = 4;
const STATE_ERROR: i32 = 5;

const ROLE_NONE: i32 = 0;
const ROLE_HOST: i32 = 1;
const ROLE_CLIENT: i32 = 2;

const EV_TICKET: i32 = 1;
const EV_CONNECTED: i32 = 2;
const EV_DISCONNECTED: i32 = 3;
const EV_ERROR: i32 = 4;
const EV_PATH: i32 = 5;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct IrohPpssppPeer {
	pub slot: i32,
	pub direct: i32,
	pub ping_ms: i32,
	pub rtt_ms: i32,
}

#[repr(C)]
pub struct IrohPpssppStatus {
	pub state: i32,
	pub role: i32,
	pub my_slot: i32,
	pub peer_count: i32,
	pub peers: [IrohPpssppPeer; MAX_PEERS],
}

struct PeerState {
	slot: i32,
	direct: bool,
	ping_ms: i32,
	rtt_ms: i32,
	info: String,
}

struct Shared {
	state: i32,
	role: i32,
	my_slot: i32,
	peers: Vec<PeerState>,
	events: VecDeque<(i32, String)>,
	local_info: String,
}

static SHARED: Mutex<Shared> = Mutex::new(Shared {
	state: STATE_IDLE,
	role: ROLE_NONE,
	my_slot: -1,
	peers: Vec::new(),
	events: VecDeque::new(),
	local_info: String::new(),
});

struct Session {
	task: JoinHandle<()>,
	endpoint: watch::Receiver<Option<Endpoint>>,
	info: watch::Sender<String>,
}

static SESSION: Mutex<Option<Session>> = Mutex::new(None);
// Bumped by every start and stop, so a finished session's tasks can't touch the next one's state.
static GENERATION: AtomicU64 = AtomicU64::new(0);

fn runtime() -> &'static Runtime {
	static RT: OnceLock<Runtime> = OnceLock::new();
	RT.get_or_init(|| {
		tokio::runtime::Builder::new_multi_thread()
			.worker_threads(2)
			.thread_name("iroh-p2p")
			.enable_all()
			.build()
			.expect("tokio runtime")
	})
}

fn lock() -> std::sync::MutexGuard<'static, Shared> {
	SHARED.lock().unwrap_or_else(|e| e.into_inner())
}

// Runs f on the shared state if session gen is still the current one.
fn with_session<R>(gen: u64, f: impl FnOnce(&mut Shared) -> R) -> Option<R> {
	let mut s = lock();
	if GENERATION.load(Ordering::SeqCst) != gen {
		return None;
	}
	Some(f(&mut s))
}

fn push_event(gen: u64, kind: i32, text: String) {
	with_session(gen, |s| {
		if s.events.len() > 64 {
			s.events.pop_front();
		}
		s.events.push_back((kind, text));
	});
}

fn fail(gen: u64, msg: String) {
	with_session(gen, |s| {
		s.state = STATE_ERROR;
		s.events.push_back((EV_ERROR, msg));
	});
}

fn virtual_ip(slot: i32) -> String {
	format!("10.254.0.{}", slot + 1)
}

// Finds a ticket in pasted text: the first word that parses as one, so a ticket pasted with a
// message or line breaks around it still works.
fn find_ticket(text: &str) -> Option<EndpointTicket> {
	let compact: String = text.split_whitespace().collect::<Vec<_>>().join(" ");
	for word in compact.split(|c: char| !c.is_ascii_alphanumeric()) {
		let word = word.to_ascii_lowercase();
		if let Some(pos) = word.find(EndpointTicket::KIND) {
			if let Ok(t) = EndpointTicket::from_str(&word[pos..]) {
				return Some(t);
			}
		}
	}
	// A ticket broken across lines: try again with all whitespace gone.
	let joined: String = text.chars().filter(|c| !c.is_whitespace()).collect::<String>().to_ascii_lowercase();
	let pos = joined.find(EndpointTicket::KIND)?;
	let end = joined[pos..].find(|c: char| !c.is_ascii_alphanumeric()).map(|e| pos + e).unwrap_or(joined.len());
	EndpointTicket::from_str(&joined[pos..end]).ok()
}

async fn bind_endpoint() -> Result<Endpoint, String> {
	Endpoint::builder(presets::N0)
		.alpns(vec![ALPN.to_vec()])
		.bind()
		.await
		.map_err(|e| format!("Couldn't start the iroh endpoint: {e}"))
}

fn selected_path(conn: &Connection) -> Option<(bool, Duration)> {
	let paths = conn.paths();
	let path = paths.iter().find(|p| p.is_selected())?;
	Some((path.is_ip(), path.rtt()))
}

// ---- Framing ----

async fn write_frame(send: &mut SendStream, kind: u8, payload: &[u8]) -> Result<(), String> {
	let mut buf = Vec::with_capacity(5 + payload.len());
	buf.extend_from_slice(&((payload.len() + 1) as u32).to_be_bytes());
	buf.push(kind);
	buf.extend_from_slice(payload);
	send.write_all(&buf).await.map_err(|e| e.to_string())
}

async fn read_frame(recv: &mut RecvStream) -> Result<(u8, Vec<u8>), String> {
	let mut len = [0u8; 4];
	recv.read_exact(&mut len).await.map_err(|e| e.to_string())?;
	let len = u32::from_be_bytes(len) as usize;
	if len == 0 || len > MAX_FRAME {
		return Err(format!("bad frame length {len}"));
	}
	let mut buf = vec![0u8; len];
	recv.read_exact(&mut buf).await.map_err(|e| e.to_string())?;
	let kind = buf.remove(0);
	Ok((kind, buf))
}

// ---- Control stream ----

// Runs one connection's control stream until it ends. peer_slot is the slot whose stats this updates
// (the client's on the host, 0 for the host on a client).
async fn run_control(gen: u64, conn: Connection, mut send: SendStream, mut recv: RecvStream, peer_slot: i32, hello: Option<i32>, mut info: watch::Receiver<String>) {
	let start = Instant::now();
	let (pong_tx, mut pong_rx) = mpsc::unbounded_channel::<Vec<u8>>();

	let reader = {
		let conn = conn.clone();
		async move {
			loop {
				let (kind, payload) = match read_frame(&mut recv).await {
					Ok(f) => f,
					Err(_) => return,
				};
				match kind {
					MSG_HELLO if !payload.is_empty() => {
						let slot = payload[0] as i32;
						with_session(gen, |s| s.my_slot = slot);
					}
					MSG_PING => {
						let _ = pong_tx.send(payload);
					}
					MSG_PONG if payload.len() == 8 => {
						let sent = u64::from_be_bytes(payload[..8].try_into().unwrap());
						let ping = (start.elapsed().as_millis() as u64).saturating_sub(sent) as i32;
						let path = selected_path(&conn);
						let changed = with_session(gen, |s| {
							let mut changed = None;
							if let Some(p) = s.peers.iter_mut().find(|p| p.slot == peer_slot) {
								p.ping_ms = ping;
								if let Some((direct, rtt)) = path {
									p.rtt_ms = rtt.as_millis() as i32;
									if p.direct != direct {
										p.direct = direct;
										changed = Some(direct);
									}
								}
							}
							changed
						});
						if let Some(Some(direct)) = changed {
							push_event(gen, EV_PATH, format!("{}\t{}", peer_slot, if direct { "direct" } else { "relay" }));
						}
					}
					MSG_INFO => {
						let text = String::from_utf8_lossy(&payload).into_owned();
						with_session(gen, |s| {
							if let Some(p) = s.peers.iter_mut().find(|p| p.slot == peer_slot) {
								p.info = text;
							}
						});
					}
					_ => {}
				}
			}
		}
	};

	let writer = async move {
		if let Some(slot) = hello {
			if write_frame(&mut send, MSG_HELLO, &[slot as u8]).await.is_err() {
				return;
			}
		}
		let first = info.borrow_and_update().clone();
		if write_frame(&mut send, MSG_INFO, first.as_bytes()).await.is_err() {
			return;
		}
		let mut ticker = tokio::time::interval(PING_INTERVAL);
		ticker.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);
		loop {
			tokio::select! {
				_ = ticker.tick() => {
					let now = start.elapsed().as_millis() as u64;
					if write_frame(&mut send, MSG_PING, &now.to_be_bytes()).await.is_err() {
						return;
					}
				}
				pong = pong_rx.recv() => {
					let Some(pong) = pong else { return };
					if write_frame(&mut send, MSG_PONG, &pong).await.is_err() {
						return;
					}
				}
				changed = info.changed() => {
					if changed.is_err() {
						return;
					}
					let text = info.borrow_and_update().clone();
					if write_frame(&mut send, MSG_INFO, text.as_bytes()).await.is_err() {
						return;
					}
				}
			}
		}
	};

	tokio::select! {
		_ = reader => {}
		_ = writer => {}
	}
}

// ---- TCP over QUIC ----

async fn pipe(tcp: TcpStream, mut send: SendStream, mut recv: RecvStream) {
	let _ = tcp.set_nodelay(true);
	let (mut tcp_read, mut tcp_write) = tcp.into_split();
	// Each direction ends on its own, so a half-closed TCP connection stays half-open, as it would
	// without the tunnel.
	let up = async {
		let ok = tokio::io::copy(&mut tcp_read, &mut send).await.is_ok();
		if ok {
			let _ = send.finish();
		} else {
			let _ = send.reset(VarInt::from_u32(1));
		}
	};
	let down = async {
		let ok = tokio::io::copy(&mut recv, &mut tcp_write).await.is_ok();
		if ok {
			let _ = tcp_write.shutdown().await;
		} else {
			let _ = recv.stop(VarInt::from_u32(1));
		}
	};
	tokio::join!(up, down);
}

// Test hooks (cargo feature "test-hooks", examples/two_peers.rs): two players on one machine, and a
// ticket without direct addresses. Not in PPSSPP's builds.
#[cfg(feature = "test-hooks")]
static TEST_HOST_PORT_SHIFT: std::sync::atomic::AtomicU16 = std::sync::atomic::AtomicU16::new(0);
#[cfg(feature = "test-hooks")]
static TEST_RELAY_ONLY: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

/// Test only: the host connects to its servers' ports plus shift, so a client can run on the same
/// machine.
#[cfg(feature = "test-hooks")]
#[no_mangle]
pub extern "C" fn iroh_ppsspp_test_set_host_port_shift(shift: u16) {
	TEST_HOST_PORT_SHIFT.store(shift, Ordering::SeqCst);
}

/// Test only: a client dials with just the relay from the ticket, as from behind a NAT that hides
/// the host's addresses. It starts through the relay, then hole punching may move it to a direct path.
#[cfg(feature = "test-hooks")]
#[no_mangle]
pub extern "C" fn iroh_ppsspp_test_set_relay_only(on: i32) {
	TEST_RELAY_ONLY.store(on != 0, Ordering::SeqCst);
}

fn host_port(port: u16) -> u16 {
	#[cfg(feature = "test-hooks")]
	return port + TEST_HOST_PORT_SHIFT.load(Ordering::SeqCst);
	#[cfg(not(feature = "test-hooks"))]
	port
}

fn dial_addr(ticket: &EndpointTicket) -> iroh::EndpointAddr {
	let addr = ticket.endpoint_addr().clone();
	#[cfg(feature = "test-hooks")]
	if TEST_RELAY_ONLY.load(Ordering::SeqCst) {
		let relays: Vec<_> = addr.addrs.iter().filter(|a| a.is_relay()).cloned().collect();
		return iroh::EndpointAddr::from_parts(addr.id, relays);
	}
	addr
}

async fn connect_local(port: u16, slot: i32) -> std::io::Result<TcpStream> {
	let port = host_port(port);
	let target = SocketAddr::V4(SocketAddrV4::new(Ipv4Addr::LOCALHOST, port));
	// From 127.254.0.N, so the ad hoc server sees one address per player. Not every system has the
	// whole 127/8 on loopback (macOS doesn't): connect from 127.0.0.1 there.
	let source = Ipv4Addr::new(127, 254, 0, (slot + 1) as u8);
	let socket = TcpSocket::new_v4()?;
	if socket.bind(SocketAddr::V4(SocketAddrV4::new(source, 0))).is_ok() {
		if let Ok(stream) = socket.connect(target).await {
			return Ok(stream);
		}
	}
	TcpStream::connect(target).await
}

// ---- Host ----

async fn host_session(gen: u64, endpoint_tx: watch::Sender<Option<Endpoint>>, info: watch::Receiver<String>) {
	let endpoint = match bind_endpoint().await {
		Ok(e) => e,
		Err(e) => return fail(gen, e),
	};
	endpoint_tx.send_replace(Some(endpoint.clone()));

	// Wait to reach a relay, so the ticket carries the relay URL and works from behind any NAT. Go on
	// without it after a while: a LAN partner can still use the direct addresses.
	let _ = tokio::time::timeout(Duration::from_secs(10), endpoint.online()).await;
	let ticket = EndpointTicket::new(endpoint.addr()).encode_string();
	with_session(gen, |s| {
		s.state = STATE_WAITING;
		s.my_slot = 0;
	});
	push_event(gen, EV_TICKET, ticket);

	let mut clients = JoinSet::new();
	loop {
		tokio::select! {
			incoming = endpoint.accept() => {
				let Some(incoming) = incoming else { break };
				let info = info.clone();
				clients.spawn(async move {
					let conn = match incoming.accept() {
						Ok(accepting) => match accepting.await {
							Ok(conn) => conn,
							Err(_) => return,
						},
						Err(_) => return,
					};
					host_client(gen, conn, info).await;
				});
			}
			Some(_) = clients.join_next(), if !clients.is_empty() => {}
		}
	}
}

async fn host_client(gen: u64, conn: Connection, info: watch::Receiver<String>) {
	if conn.alpn() != ALPN {
		conn.close(VarInt::from_u32(2), b"wrong protocol");
		return;
	}
	let slot = with_session(gen, |s| {
		let slot = (1..=MAX_PEERS as i32 - 1).find(|n| !s.peers.iter().any(|p| p.slot == *n))?;
		let direct = selected_path(&conn).map(|p| p.0).unwrap_or(false);
		s.peers.push(PeerState { slot, direct, ping_ms: -1, rtt_ms: -1, info: String::new() });
		s.state = STATE_CONNECTED;
		Some((slot, direct))
	})
	.flatten();
	let Some((slot, direct)) = slot else {
		conn.close(VarInt::from_u32(3), b"room full");
		return;
	};
	push_event(gen, EV_CONNECTED, format!("{}\t{}\t{}", slot, if direct { "direct" } else { "relay" }, virtual_ip(slot)));

	let mut streams = JoinSet::new();
	loop {
		tokio::select! {
			accepted = conn.accept_bi() => {
				let Ok((send, mut recv)) = accepted else { break };
				let conn = conn.clone();
				let info = info.clone();
				streams.spawn(async move {
					let mut header = [0u8; 1];
					if recv.read_exact(&mut header).await.is_err() {
						return;
					}
					if header[0] == STREAM_CONTROL {
						run_control(gen, conn, send, recv, slot, Some(slot), info).await;
						return;
					}
					let Some(&port) = PORTS.get(header[0] as usize - 1) else {
						let _ = recv.stop(VarInt::from_u32(4));
						return;
					};
					match connect_local(port, slot).await {
						Ok(tcp) => pipe(tcp, send, recv).await,
						Err(_) => {
							let _ = recv.stop(VarInt::from_u32(5));
						}
					}
				});
			}
			Some(_) = streams.join_next(), if !streams.is_empty() => {}
		}
	}
	drop(streams);

	with_session(gen, |s| {
		s.peers.retain(|p| p.slot != slot);
		if s.peers.is_empty() && s.state == STATE_CONNECTED {
			s.state = STATE_WAITING;
		}
	});
	push_event(gen, EV_DISCONNECTED, format!("{}\t{}", slot, virtual_ip(slot)));
}

// ---- Client ----

async fn bind_listeners() -> Result<Vec<TcpListener>, String> {
	let mut listeners = Vec::new();
	for port in PORTS {
		let addr = SocketAddr::V4(SocketAddrV4::new(Ipv4Addr::LOCALHOST, port));
		// A stopped session lets its ports go a moment later: try for a bit.
		let mut tries = 0;
		let listener = loop {
			match TcpListener::bind(addr).await {
				Ok(l) => break l,
				Err(_) if tries < 20 => {
					tries += 1;
					tokio::time::sleep(Duration::from_millis(100)).await;
				}
				Err(_) => return Err(format!("Port {port} is in use (is the built-in ad hoc server on?)")),
			}
		};
		listeners.push(listener);
	}
	Ok(listeners)
}

async fn client_session(gen: u64, ticket: EndpointTicket, endpoint_tx: watch::Sender<Option<Endpoint>>, info: watch::Receiver<String>) {
	let listeners = match bind_listeners().await {
		Ok(l) => l,
		Err(e) => return fail(gen, e),
	};
	let endpoint = match bind_endpoint().await {
		Ok(e) => e,
		Err(e) => return fail(gen, e),
	};
	endpoint_tx.send_replace(Some(endpoint.clone()));
	with_session(gen, |s| s.state = STATE_CONNECTING);

	let conn = match tokio::time::timeout(Duration::from_secs(45), endpoint.connect(dial_addr(&ticket), ALPN)).await {
		Ok(Ok(conn)) => conn,
		Ok(Err(e)) => return fail(gen, format!("Couldn't reach the room: {e}")),
		Err(_) => return fail(gen, "Couldn't reach the room (timed out)".to_string()),
	};
	let direct = selected_path(&conn).map(|p| p.0).unwrap_or(false);
	with_session(gen, |s| {
		s.peers.clear();
		s.peers.push(PeerState { slot: 0, direct, ping_ms: -1, rtt_ms: -1, info: String::new() });
		s.state = STATE_CONNECTED;
	});

	let mut tasks = JoinSet::new();
	match conn.open_bi().await {
		Ok((mut send, recv)) => {
			if send.write_all(&[STREAM_CONTROL]).await.is_err() {
				return fail(gen, "The room closed the connection".to_string());
			}
			tasks.spawn(run_control(gen, conn.clone(), send, recv, 0, None, info.clone()));
		}
		Err(e) => return fail(gen, format!("Couldn't open the control stream: {e}")),
	}

	// Wait for the host's HELLO (our slot) before reporting the connection, so the event carries our
	// virtual IP. Report it anyway after a moment.
	for _ in 0..30 {
		if with_session(gen, |s| s.my_slot).unwrap_or(-1) > 0 {
			break;
		}
		tokio::time::sleep(Duration::from_millis(100)).await;
	}
	let my_slot = with_session(gen, |s| s.my_slot).unwrap_or(-1);
	let my_ip = if my_slot > 0 { virtual_ip(my_slot) } else { String::new() };
	push_event(gen, EV_CONNECTED, format!("0\t{}\t{}", if direct { "direct" } else { "relay" }, my_ip));

	let [l0, l1, l2]: [TcpListener; 3] = listeners.try_into().ok().unwrap();
	loop {
		let (tcp, index) = tokio::select! {
			r = l0.accept() => (r, 0u8),
			r = l1.accept() => (r, 1u8),
			r = l2.accept() => (r, 2u8),
			reason = conn.closed() => {
				let _ = reason;
				break;
			}
			Some(_) = tasks.join_next(), if !tasks.is_empty() => continue,
		};
		let Ok((tcp, _)) = tcp else { continue };
		let conn = conn.clone();
		tasks.spawn(async move {
			let Ok((mut send, recv)) = conn.open_bi().await else { return };
			if send.write_all(&[index + 1]).await.is_err() {
				return;
			}
			pipe(tcp, send, recv).await;
		});
	}
	drop(tasks);
	with_session(gen, |s| {
		s.peers.clear();
		s.state = STATE_ERROR;
	});
	push_event(gen, EV_DISCONNECTED, "0\t".to_string());
	push_event(gen, EV_ERROR, "The room closed or the connection was lost".to_string());
}

// ---- C API ----

fn start(role: i32, ticket: Option<EndpointTicket>) {
	stop_session();
	let gen = GENERATION.fetch_add(1, Ordering::SeqCst) + 1;
	let local_info = {
		let mut s = lock();
		s.state = if role == ROLE_HOST { STATE_STARTING } else { STATE_CONNECTING };
		s.role = role;
		s.my_slot = -1;
		s.peers.clear();
		s.events.clear();
		s.local_info.clone()
	};
	let (endpoint_tx, endpoint_rx) = watch::channel(None);
	let (info_tx, info_rx) = watch::channel(local_info);
	let task = match ticket {
		None => runtime().spawn(host_session(gen, endpoint_tx, info_rx)),
		Some(t) => runtime().spawn(client_session(gen, t, endpoint_tx, info_rx)),
	};
	*SESSION.lock().unwrap_or_else(|e| e.into_inner()) = Some(Session { task, endpoint: endpoint_rx, info: info_tx });
}

fn stop_session() {
	GENERATION.fetch_add(1, Ordering::SeqCst);
	let session = SESSION.lock().unwrap_or_else(|e| e.into_inner()).take();
	if let Some(session) = session {
		// Dropping the session task drops every connection and stream task under it.
		session.task.abort();
		let endpoint = session.endpoint.borrow().clone();
		if let Some(endpoint) = endpoint {
			runtime().spawn(async move { endpoint.close().await });
		}
	}
	let mut s = lock();
	s.state = STATE_IDLE;
	s.role = ROLE_NONE;
	s.my_slot = -1;
	s.peers.clear();
}

fn copy_out(text: &str, buf: *mut c_char, cap: usize) -> i32 {
	if buf.is_null() || cap == 0 {
		return text.len() as i32;
	}
	let n = text.len().min(cap - 1);
	unsafe {
		std::ptr::copy_nonoverlapping(text.as_ptr(), buf as *mut u8, n);
		*buf.add(n) = 0;
	}
	n as i32
}

unsafe fn str_arg<'a>(p: *const c_char) -> Option<&'a str> {
	if p.is_null() {
		return None;
	}
	CStr::from_ptr(p).to_str().ok()
}

/// Opens a room: starts the endpoint and accepts clients. The ticket arrives as IROH_PPSSPP_EV_TICKET.
#[no_mangle]
pub extern "C" fn iroh_ppsspp_host() -> i32 {
	start(ROLE_HOST, None);
	0
}

/// Joins the room in ticket (pasted text that contains one). Returns 0, or -1 if there's no valid
/// ticket in it.
#[no_mangle]
pub unsafe extern "C" fn iroh_ppsspp_join(ticket: *const c_char) -> i32 {
	let Some(text) = str_arg(ticket) else { return -1 };
	let Some(ticket) = find_ticket(text) else { return -1 };
	start(ROLE_CLIENT, Some(ticket));
	0
}

/// Returns 1 if text contains a valid ticket.
#[no_mangle]
pub unsafe extern "C" fn iroh_ppsspp_ticket_is_valid(text: *const c_char) -> i32 {
	str_arg(text).and_then(find_ticket).is_some() as i32
}

/// Ends the session, closing every connection.
#[no_mangle]
pub extern "C" fn iroh_ppsspp_stop() {
	stop_session();
}

/// Takes the oldest event. Returns 1 and fills type and buf (text, cut to fit), or 0 if there's none.
#[no_mangle]
pub unsafe extern "C" fn iroh_ppsspp_poll_event(kind: *mut i32, buf: *mut c_char, cap: usize) -> i32 {
	let event = lock().events.pop_front();
	let Some((k, text)) = event else { return 0 };
	if !kind.is_null() {
		*kind = k;
	}
	copy_out(&text, buf, cap);
	1
}

#[no_mangle]
pub unsafe extern "C" fn iroh_ppsspp_get_status(out: *mut IrohPpssppStatus) {
	if out.is_null() {
		return;
	}
	let s = lock();
	let out = &mut *out;
	out.state = s.state;
	out.role = s.role;
	out.my_slot = s.my_slot;
	out.peers = [IrohPpssppPeer::default(); MAX_PEERS];
	let n = s.peers.len().min(MAX_PEERS);
	out.peer_count = n as i32;
	for (i, p) in s.peers.iter().take(n).enumerate() {
		out.peers[i] = IrohPpssppPeer { slot: p.slot, direct: p.direct as i32, ping_ms: p.ping_ms, rtt_ms: p.rtt_ms };
	}
}

/// Sets the short text sent to every connected peer, now and whenever it changes.
#[no_mangle]
pub unsafe extern "C" fn iroh_ppsspp_set_local_info(text: *const c_char) {
	let text = str_arg(text).unwrap_or("").to_string();
	lock().local_info = text.clone();
	if let Some(session) = SESSION.lock().unwrap_or_else(|e| e.into_inner()).as_ref() {
		session.info.send_replace(text);
	}
}

/// What the peer at index (as in the status) last told us. Returns its length, or -1 for no peer.
#[no_mangle]
pub unsafe extern "C" fn iroh_ppsspp_peer_info(index: i32, buf: *mut c_char, cap: usize) -> i32 {
	let s = lock();
	match s.peers.get(index.max(0) as usize) {
		Some(p) if index >= 0 => copy_out(&p.info, buf, cap),
		_ => -1,
	}
}

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn tickets_in_pasted_text() {
		let rt = runtime();
		let ticket = rt.block_on(async {
			let ep = bind_endpoint().await.unwrap();
			let t = EndpointTicket::new(ep.addr()).encode_string();
			ep.close().await;
			t
		});
		assert!(find_ticket(&ticket).is_some());
		assert!(find_ticket(&format!("Join my room: {ticket} !")).is_some());
		let (a, b) = ticket.split_at(ticket.len() / 2);
		assert!(find_ticket(&format!("{a}\n{b}\n")).is_some());
		assert!(find_ticket(&ticket.to_uppercase()).is_some());
		assert!(find_ticket("endpointabc").is_none());
		assert!(find_ticket("").is_none());
		assert!(find_ticket(&ticket[..ticket.len() - 4]).is_none());
	}
}
