// Two-process test of the tunnel through its C interface, the way PPSSPP uses it.
//
//   cargo run --release --features test-hooks --example two_peers -- host
//   cargo run --release --features test-hooks --example two_peers -- join <ticket> [relay-only]
//
// The host stands in echo servers for PPSSPP's (on the real ports plus 10000, since the client's
// listeners take the real ones on the same machine) and reports where each connection came from.
// The client joins, then sends data through each forwarded port and checks the echo.

use std::ffi::{c_char, CString};
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::time::{Duration, Instant};

use iroh_ppsspp::*;

const PORTS: [u16; 3] = [27312, 27313, 27314];
const SHIFT: u16 = 10000;

fn poll_events(tag: &str) -> Vec<(i32, String)> {
	let mut out = Vec::new();
	let mut buf = vec![0u8; 2048];
	let mut kind = 0i32;
	while unsafe { iroh_ppsspp_poll_event(&mut kind, buf.as_mut_ptr() as *mut c_char, buf.len()) } == 1 {
		let text = unsafe { std::ffi::CStr::from_ptr(buf.as_ptr() as *const c_char) }.to_string_lossy().into_owned();
		let name = match kind { 1 => "TICKET", 2 => "CONNECTED", 3 => "DISCONNECTED", 4 => "ERROR", 5 => "PATH", _ => "?" };
		if kind != 1 {
			println!("[{tag}] event {name}: {}", text.replace('\t', " | "));
		}
		out.push((kind, text));
	}
	out
}

fn status() -> IrohPpssppStatus {
	let mut s: IrohPpssppStatus = unsafe { std::mem::zeroed() };
	unsafe { iroh_ppsspp_get_status(&mut s) };
	s
}

fn describe(s: &IrohPpssppStatus) -> String {
	let peers: Vec<String> = (0..s.peer_count as usize)
		.map(|i| {
			let p = s.peers[i];
			format!("slot {} {} ping {} ms rtt {} ms", p.slot, if p.direct != 0 { "DIRECT" } else { "RELAY" }, p.ping_ms, p.rtt_ms)
		})
		.collect();
	format!("state {} role {} my_slot {} peers [{}]", s.state, s.role, s.my_slot, peers.join("; "))
}

fn echo_server(port: u16) {
	let listener = TcpListener::bind(("127.0.0.1", port)).expect("echo bind");
	std::thread::spawn(move || {
		for conn in listener.incoming() {
			let Ok(mut conn) = conn else { continue };
			println!("[host] port {} connection from {}", port - SHIFT, conn.peer_addr().unwrap());
			std::thread::spawn(move || {
				let mut buf = vec![0u8; 65536];
				loop {
					match conn.read(&mut buf) {
						Ok(0) | Err(_) => break,
						Ok(n) => {
							if conn.write_all(&buf[..n]).is_err() {
								break;
							}
						}
					}
				}
			});
		}
	});
}

fn host() {
	for p in PORTS {
		echo_server(p + SHIFT);
	}
	iroh_ppsspp_test_set_host_port_shift(SHIFT);
	let info = CString::new("host-info:fps60").unwrap();
	unsafe { iroh_ppsspp_set_local_info(info.as_ptr()) };
	let start = Instant::now();
	iroh_ppsspp_host();
	loop {
		for (kind, text) in poll_events("host") {
			if kind == 1 {
				println!("TICKET {text}");
				println!("[host] room open after {} ms, ticket {} chars", start.elapsed().as_millis(), text.len());
			}
		}
		std::thread::sleep(Duration::from_millis(500));
		if start.elapsed().as_secs() % 5 == 0 {
			let s = status();
			let mut buf = vec![0u8; 256];
			let infos: Vec<String> = (0..s.peer_count)
				.map(|i| {
					unsafe { iroh_ppsspp_peer_info(i, buf.as_mut_ptr() as *mut c_char, buf.len()) };
					unsafe { std::ffi::CStr::from_ptr(buf.as_ptr() as *const c_char) }.to_string_lossy().into_owned()
				})
				.collect();
			println!("[host] {} infos {:?}", describe(&s), infos);
		}
		if start.elapsed().as_secs() > 150 {
			break;
		}
	}
	iroh_ppsspp_stop();
}

fn roundtrip(port: u16, size: usize) -> Result<Duration, String> {
	let mut conn = TcpStream::connect(("127.0.0.1", port)).map_err(|e| e.to_string())?;
	conn.set_nodelay(true).ok();
	conn.set_read_timeout(Some(Duration::from_secs(20))).ok();
	let data: Vec<u8> = (0..size).map(|i| (i * 31 + port as usize) as u8).collect();
	let start = Instant::now();
	let writer = {
		let mut w = conn.try_clone().unwrap();
		let data = data.clone();
		std::thread::spawn(move || w.write_all(&data))
	};
	let mut back = vec![0u8; size];
	conn.read_exact(&mut back).map_err(|e| format!("read: {e}"))?;
	let elapsed = start.elapsed();
	writer.join().unwrap().map_err(|e| e.to_string())?;
	if back != data {
		return Err("echo differs".into());
	}
	Ok(elapsed)
}

fn join(ticket: &str, relay_only: bool) {
	iroh_ppsspp_test_set_relay_only(relay_only as i32);
	let info = CString::new("client-info:fps30").unwrap();
	unsafe { iroh_ppsspp_set_local_info(info.as_ptr()) };
	let bad = CString::new("endpointnotaticket").unwrap();
	assert_eq!(unsafe { iroh_ppsspp_join(bad.as_ptr()) }, -1, "a bad ticket must be refused");
	// Pasted with text around it and a line break inside, as from a chat app.
	let (a, b) = ticket.split_at(ticket.len() / 2);
	let pasted = CString::new(format!("Entra ai: {a}\n{b} \n")).unwrap();
	let start = Instant::now();
	assert_eq!(unsafe { iroh_ppsspp_join(pasted.as_ptr()) }, 0);
	loop {
		poll_events("client");
		let s = status();
		if s.state == 4 && s.my_slot > 0 && s.peers[0].ping_ms >= 0 {
			println!("[client] connected after {} ms: {}", start.elapsed().as_millis(), describe(&s));
			break;
		}
		if s.state == 5 || start.elapsed().as_secs() > 60 {
			println!("[client] FAILED: {}", describe(&s));
			std::process::exit(1);
		}
		std::thread::sleep(Duration::from_millis(50));
	}
	let mut buf = vec![0u8; 256];
	unsafe { iroh_ppsspp_peer_info(0, buf.as_mut_ptr() as *mut c_char, buf.len()) };
	println!("[client] host's info: {}", unsafe { std::ffi::CStr::from_ptr(buf.as_ptr() as *const c_char) }.to_string_lossy());

	let mut ok = true;
	for &port in &PORTS {
		for &size in &[100usize, 300_000, 4_000_000] {
			match roundtrip(port, size) {
				Ok(t) => println!("[client] port {port}: {size} bytes echoed in {} ms", t.as_millis()),
				Err(e) => {
					println!("[client] port {port}: {size} bytes FAILED: {e}");
					ok = false;
				}
			}
		}
	}
	// Small messages, like adhocctl and PDP traffic.
	let mut lat = Vec::new();
	for _ in 0..20 {
		if let Ok(t) = roundtrip(PORTS[1], 64) {
			lat.push(t.as_secs_f64() * 1000.0);
		}
	}
	lat.sort_by(|a, b| a.partial_cmp(b).unwrap());
	if !lat.is_empty() {
		println!("[client] 64-byte round trips incl. TCP connect: min {:.1} ms, median {:.1} ms", lat[0], lat[lat.len() / 2]);
	}
	// Four at once.
	let handles: Vec<_> = (0..4).map(|i| std::thread::spawn(move || roundtrip(PORTS[i % 2], 500_000))).collect();
	for h in handles {
		match h.join().unwrap() {
			Ok(t) => println!("[client] parallel 500 KB echoed in {} ms", t.as_millis()),
			Err(e) => {
				println!("[client] parallel FAILED: {e}");
				ok = false;
			}
		}
	}
	// Watch the path for a while (with relay-only, hole punching may move it to direct).
	for _ in 0..8 {
		std::thread::sleep(Duration::from_secs(1));
		poll_events("client");
	}
	println!("[client] final: {}", describe(&status()));
	iroh_ppsspp_stop();
	println!("[client] after stop: {}", describe(&status()));
	println!("{}", if ok { "RESULT PASS" } else { "RESULT FAIL" });
	std::process::exit(if ok { 0 } else { 1 });
}

fn main() {
	let args: Vec<String> = std::env::args().collect();
	match args.get(1).map(|s| s.as_str()) {
		Some("host") => host(),
		Some("join") => join(&args[2], args.get(3).map(|s| s == "relay-only").unwrap_or(false)),
		_ => eprintln!("usage: two_peers host | two_peers join <ticket> [relay-only]"),
	}
}
