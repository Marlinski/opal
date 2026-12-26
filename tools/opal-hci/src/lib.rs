//! OPAL HCI, host side (docs/hci.md): packet framing, parsing, a controller client over USB serial or a
//! Unix socket (opald), and the derivation of IP addresses from a node's public key.

use std::collections::HashMap;
use std::io::{Read, Write};
use std::sync::atomic::{AtomicU8, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Condvar, Mutex};
use std::thread;
use std::time::Duration;

use sha2::{Digest, Sha256};

pub const PROTO_IPV4: u16 = 0x0800;
pub const PROTO_IPV6: u16 = 0x86DD;
pub const PROTO_LOCAL1: u16 = 0x88B5;
pub const MTU: usize = 1440;
pub const MAX_PACKET: usize = 1600;

pub type Addr = [u8; 6];

pub fn addr_str(a: &Addr) -> String {
    a.iter().map(|b| format!("{b:02x}")).collect::<Vec<_>>().join(":")
}

pub fn addr_parse(s: &str) -> Option<Addr> {
    let v: Vec<u8> = s.split(':').filter_map(|x| u8::from_str_radix(x, 16).ok()).collect();
    v.try_into().ok()
}

// ------------------------------------------------------------------ framing

pub fn cobs_encode(input: &[u8]) -> Vec<u8> {
    let mut out = vec![0u8];
    let mut code_at = 0;
    let mut code = 1u8;
    for &b in input {
        if b != 0 {
            out.push(b);
            code += 1;
        }
        if b == 0 || code == 0xFF {
            out[code_at] = code;
            code = 1;
            code_at = out.len();
            out.push(0);
        }
    }
    out[code_at] = code;
    out
}

pub fn cobs_decode(input: &[u8]) -> Option<Vec<u8>> {
    let mut out = Vec::with_capacity(input.len());
    let mut i = 0;
    while i < input.len() {
        let code = input[i] as usize;
        if code == 0 {
            return None;
        }
        i += 1;
        let end = i + code - 1;
        if end > input.len() {
            return None;
        }
        out.extend_from_slice(&input[i..end]);
        i = end;
        if code != 0xFF && i < input.len() {
            out.push(0);
        }
    }
    Some(out)
}

/// One packet as it travels: 0x00 COBS(packet) 0x00.
pub fn frame(packet: &[u8]) -> Vec<u8> {
    let mut v = Vec::with_capacity(packet.len() + packet.len() / 254 + 3);
    v.push(0);
    v.extend(cobs_encode(packet));
    v.push(0);
    v
}

/// Splits a byte stream into packets; text between packets (the controller's console) is dropped.
#[derive(Default)]
pub struct Deframer {
    buf: Vec<u8>,
}

impl Deframer {
    pub fn push(&mut self, data: &[u8]) -> Vec<Vec<u8>> {
        self.buf.extend_from_slice(data);
        let mut out = Vec::new();
        loop {
            let Some(z) = self.buf.iter().position(|&b| b == 0) else {
                if self.buf.len() > 8192 {
                    self.buf.clear();
                }
                break;
            };
            self.buf.drain(..z);
            let Some(e) = self.buf[1..].iter().position(|&b| b == 0).map(|p| p + 1) else { break };
            let body: Vec<u8> = self.buf[1..e].to_vec();
            self.buf.drain(..e); // the closing zero may open the next packet
            if body.is_empty() {
                continue;
            }
            if let Some(p) = cobs_decode(&body) {
                if !p.is_empty() {
                    out.push(p);
                }
            }
        }
        out
    }
}

// ------------------------------------------------------------------ packets

#[derive(Clone, Debug)]
pub struct Nbr {
    pub event: u8, // 0 new, 1 updated, 2 away, 3 back, 4 lost, 0xFF present
    pub slot: u8,
    pub addr: Addr,
    pub pub_key: [u8; 32],
    pub rssi: i8,
    pub age_ms: u32,
    pub svc_ver: u16,
    pub away_ch: u8,
    pub away_ms: u32,
    pub contact: i8,
    pub contact_name: String,
    /// % of its beacons received (0 from firmware before link reports)
    pub ratio: u8,
    /// meshes it proved membership of: bit k-1 = mesh slot k
    pub meshes: u8,
}

/// One link of a neighbour's table (LINKS.ind).
#[derive(Clone, Debug)]
pub struct Link {
    pub addr: Addr,
    pub rssi: i8,
    pub ratio: u8,
    pub age_ms: u32,
}

pub const NBR_NEW: u8 = 0;
pub const NBR_UPDATED: u8 = 1;
pub const NBR_AWAY: u8 = 2;
pub const NBR_BACK: u8 = 3;
pub const NBR_LOST: u8 = 4;
pub const NBR_PRESENT: u8 = 0xFF;

#[derive(Clone, Debug)]
pub enum Event {
    Conf { tag: u16, delivered: bool },
    UnitData { src: Addr, rssi: i8, proto: u16, sdu: Vec<u8> },
    Group { src: Addr, rssi: i8, public: bool, scope: u8, proto: u16, sdu: Vec<u8> },
    Nbr(Nbr),
    Svc { addr: Addr, services: Vec<(u32, Vec<u8>)> },
    Chan { rendezvous: bool, channel: u8, lease_ms: u32, peer: Addr },
    Contact { index: u8, name: String, from: Addr },
    /// A neighbour's link table: scope 0 answers NBR.QUERY (None: refused), scope k a periodic report in mesh k.
    Links { from: Addr, scope: u8, links: Option<Vec<Link>> },
    /// The controller (re)started: attach and register again. Reason: ESP-IDF esp_reset_reason_t.
    Boot { reason: u8 },
    Unknown(u8),
}

pub struct Rd<'a> {
    b: &'a [u8],
    i: usize,
    pub bad: bool,
}

impl<'a> Rd<'a> {
    pub fn new(b: &'a [u8]) -> Self {
        Rd { b, i: 0, bad: false }
    }
    pub fn take(&mut self, n: usize) -> &'a [u8] {
        if self.i + n > self.b.len() {
            self.bad = true;
            return &[];
        }
        let v = &self.b[self.i..self.i + n];
        self.i += n;
        v
    }
    pub fn u8(&mut self) -> u8 {
        self.take(1).first().copied().unwrap_or(0)
    }
    pub fn i8(&mut self) -> i8 {
        self.u8() as i8
    }
    pub fn u16(&mut self) -> u16 {
        let v = self.take(2);
        if v.len() == 2 { u16::from_le_bytes([v[0], v[1]]) } else { 0 }
    }
    pub fn u16be(&mut self) -> u16 {
        let v = self.take(2);
        if v.len() == 2 { u16::from_be_bytes([v[0], v[1]]) } else { 0 }
    }
    pub fn u32(&mut self) -> u32 {
        let v = self.take(4);
        if v.len() == 4 { u32::from_le_bytes(v.try_into().unwrap()) } else { 0 }
    }
    pub fn u32be(&mut self) -> u32 {
        let v = self.take(4);
        if v.len() == 4 { u32::from_be_bytes(v.try_into().unwrap()) } else { 0 }
    }
    pub fn addr(&mut self) -> Addr {
        self.take(6).try_into().unwrap_or([0; 6])
    }
    pub fn string(&mut self) -> String {
        let n = self.u8() as usize;
        String::from_utf8_lossy(self.take(n)).into_owned()
    }
    pub fn rest(&mut self) -> &'a [u8] {
        let v = &self.b[self.i.min(self.b.len())..];
        self.i = self.b.len();
        v
    }
}

pub fn parse_event(p: &[u8]) -> Event {
    let mut r = Rd::new(&p[1..]);
    match p[0] {
        0x81 => Event::Conf { tag: r.u16(), delivered: r.u8() != 0 },
        0x82 => Event::UnitData { src: r.addr(), rssi: r.i8(), proto: r.u16be(), sdu: r.rest().to_vec() },
        0x83 => {
            let (src, rssi, scope) = (r.addr(), r.i8(), r.u8());
            Event::Group { src, rssi, public: scope == 0, scope, proto: r.u16be(), sdu: r.rest().to_vec() }
        }
        0x84 => Event::Nbr(Nbr {
            event: r.u8(),
            slot: r.u8(),
            addr: r.addr(),
            pub_key: r.take(32).try_into().unwrap_or([0; 32]),
            rssi: r.i8(),
            age_ms: r.u32(),
            svc_ver: r.u16(),
            away_ch: r.u8(),
            away_ms: r.u32(),
            contact: r.i8(),
            contact_name: r.string(),
            ratio: r.u8(),
            meshes: r.u8(),
        }),
        0x85 => {
            let addr = r.addr();
            let n = r.u8();
            let mut services = Vec::new();
            for _ in 0..n {
                let id = r.u32be();
                let l = r.u8() as usize;
                services.push((id, r.take(l).to_vec()));
            }
            Event::Svc { addr, services }
        }
        0x86 => Event::Chan { rendezvous: r.u8() != 0, channel: r.u8(), lease_ms: r.u32(), peer: r.addr() },
        0x87 => Event::Contact { index: r.u8(), name: r.string(), from: r.addr() },
        0x8A => Event::Boot { reason: r.u8() },
        0x89 => {
            let (from, scope, n) = (r.addr(), r.u8(), r.u8());
            let links = (n != 0xFF).then(|| {
                (0..n).map(|_| Link { addr: r.addr(), rssi: r.i8(), ratio: r.u8(), age_ms: r.u32() }).collect()
            });
            Event::Links { from, scope, links }
        }
        c => Event::Unknown(c),
    }
}

pub fn unitdata_req(tag: u16, dst: &Addr, proto: u16, sdu: &[u8]) -> Vec<u8> {
    let mut p = Vec::with_capacity(11 + sdu.len());
    p.push(0x40);
    p.extend_from_slice(&tag.to_le_bytes());
    p.extend_from_slice(dst);
    p.extend_from_slice(&proto.to_be_bytes());
    p.extend_from_slice(sdu);
    p
}

pub fn group_req(public: bool, proto: u16, sdu: &[u8]) -> Vec<u8> {
    let mut p = Vec::with_capacity(4 + sdu.len());
    p.push(0x41);
    p.push(if public { 0 } else { 1 });
    p.extend_from_slice(&proto.to_be_bytes());
    p.extend_from_slice(sdu);
    p
}

/// Service identifier: the first 4 bytes of SHA-256(name), big-endian.
pub fn svc_id(name: &str) -> u32 {
    let h = Sha256::digest(name.as_bytes());
    u32::from_be_bytes([h[0], h[1], h[2], h[3]])
}

// ------------------------------------------------------------------ commands

pub mod op {
    pub const INFO: u8 = 0x01;
    pub const ATTACH: u8 = 0x02;
    pub const NBR_LIST: u8 = 0x03;
    pub const SVC_REGISTER: u8 = 0x04;
    pub const SVC_WITHDRAW: u8 = 0x05;
    pub const SVC_SUBSCRIBE: u8 = 0x06;
    pub const SVC_UNSUBSCRIBE: u8 = 0x07;
    pub const GROUP_KEY: u8 = 0x08;
    pub const CHAN_RENDEZVOUS: u8 = 0x09;
    pub const CHAN_END: u8 = 0x0A;
    pub const PRIV_SET: u8 = 0x0B;
    pub const TIME_SET: u8 = 0x0C;
    pub const CONTACT_SHARE: u8 = 0x0D;
    pub const NAME_SET: u8 = 0x0E;
    pub const STATS: u8 = 0x0F;
    pub const RADIO: u8 = 0x10;
    pub const DISCOVERY: u8 = 0x11;
    pub const CONFIG_GET: u8 = 0x12;
    pub const CONFIG_SET: u8 = 0x13;
    pub const CONFIG_RESET: u8 = 0x14;
    pub const NBR_QUERY: u8 = 0x15;
    pub const MESH_JOIN: u8 = 0x16;
    pub const MESH_LEAVE: u8 = 0x17;
    pub const MESH_LIST: u8 = 0x18;
    pub const OTA_BEGIN: u8 = 0x30;
    pub const OTA_DATA: u8 = 0x31;
    pub const OTA_END: u8 = 0x32;
    pub const OTA_ABORT: u8 = 0x33;
    pub const REBOOT: u8 = 0x34;
}

pub fn status_str(st: i8) -> &'static str {
    match st {
        0 => "ok",
        -1 => "bad argument",
        -2 => "no such neighbour",
        -3 => "neighbour away",
        -4 => "busy",
        -5 => "no memory or budget exceeded",
        -6 => "radio",
        -7 => "wrong state",
        -8 => "crypto",
        -9 => "time not set",
        -10 => "feature not built",
        -20 => "unknown command",
        -21 => "malformed packet",
        -22 => "unknown setting",
        -23 => "value out of range",
        -24 => "setting could not be applied",
        -30 => "no OTA partition (flash this node over USB once)",
        -31 => "image rejected (wrong chip or corrupted)",
        -32 => "SHA-256 mismatch",
        -33 => "unexpected offset",
        -34 => "flash error",
        _ => "error",
    }
}

#[derive(Clone, Debug)]
pub struct Info {
    pub api: u8,
    pub chip: String,
    pub rev: u16,
    pub firmware: String,
    pub name: String,
    pub addr: Addr,
    pub pub_key: [u8; 32],
    pub channel: u8,
    pub privacy: bool,
    pub epoch: u32,
    pub features: u8,
    pub ota: bool,
    pub pending_verify: bool,
    pub partition: String,
    /// Data requests the host may have in flight (FLOW.ind returns them).
    pub credits: u8,
}

pub fn parse_info(b: &[u8]) -> Option<Info> {
    let mut r = Rd::new(b);
    let i = Info {
        api: r.u8(),
        chip: r.string(),
        rev: r.u16(),
        firmware: r.string(),
        name: r.string(),
        addr: r.addr(),
        pub_key: r.take(32).try_into().unwrap_or([0; 32]),
        channel: r.u8(),
        privacy: r.u8() != 0,
        epoch: r.u32(),
        features: r.u8(),
        ota: r.u8() != 0,
        pending_verify: r.u8() != 0,
        partition: r.string(),
        credits: 1,
    };
    if r.bad {
        return None;
    }
    let c = r.u8();
    Some(Info { credits: if r.bad || c == 0 { 1 } else { c }, ..i })
}

/// A runtime setting (CONFIG.GET / CONFIG.SET), see docs/hci.md.
#[derive(Clone, Debug)]
pub struct Setting {
    pub id: u8,
    pub value: i32,
    pub min: i32,
    pub max: i32,
    pub default: i32,
    pub after_reboot: bool,
    pub name: String,
}

fn parse_setting(r: &mut Rd) -> Setting {
    Setting {
        id: r.u8(),
        value: r.u32() as i32,
        min: r.u32() as i32,
        max: r.u32() as i32,
        default: r.u32() as i32,
        after_reboot: r.u8() & 1 != 0,
        name: r.string(),
    }
}

// ------------------------------------------------------------------ client

pub trait Port: Read + Write + Send {}
impl<T: Read + Write + Send> Port for T {}

#[derive(Debug)]
pub enum Up {
    Event(Event, Vec<u8>), // parsed, and the raw packet (opald forwards it)
    Closed,
}

type Waiters = Arc<Mutex<HashMap<(u8, u8), Sender<(i8, Vec<u8>)>>>>;

/// Data credits: (in flight, allowed).
type Flow = Arc<(Mutex<(u32, u32)>, Condvar)>;

/// A controller reached over USB serial or over opald's socket. Responses are matched to commands; every
/// other packet arrives on the receiver returned by `open`.
#[derive(Clone)]
pub struct Controller {
    w: Arc<Mutex<Box<dyn Write + Send>>>,
    waiters: Waiters,
    seq: Arc<AtomicU8>,
    flow: Flow,
    pub path: String,
}

impl Controller {
    pub fn open(path: &str) -> std::io::Result<(Controller, Receiver<Up>)> {
        let (r, w): (Box<dyn Read + Send>, Box<dyn Write + Send>) = if path.ends_with(".sock") {
            let s = std::os::unix::net::UnixStream::connect(path)?;
            (Box::new(s.try_clone()?), Box::new(s))
        } else {
            let s = serialport::new(path, 115200).timeout(Duration::from_millis(50)).open()?;
            (Box::new(s.try_clone()?), Box::new(s))
        };
        Ok(Self::from_parts(path, r, w))
    }

    pub fn from_parts(path: &str, mut r: Box<dyn Read + Send>, w: Box<dyn Write + Send>) -> (Controller, Receiver<Up>) {
        let (tx, rx) = mpsc::channel();
        let waiters: Waiters = Arc::new(Mutex::new(HashMap::new()));
        // over USB one data request at a time until INFO tells the controller's credits; opald's socket
        // pushes back by itself
        let allowed = if path.ends_with(".sock") { u32::MAX } else { 1 };
        let flow: Flow = Arc::new((Mutex::new((0, allowed)), Condvar::new()));
        let c = Controller {
            w: Arc::new(Mutex::new(w)),
            waiters: waiters.clone(),
            seq: Arc::new(AtomicU8::new(0)),
            flow: flow.clone(),
            path: path.into(),
        };
        thread::spawn(move || {
            let mut d = Deframer::default();
            let mut buf = [0u8; 4096];
            loop {
                match r.read(&mut buf) {
                    Ok(0) => {
                        eprintln!("opal-hci: the controller closed the link");
                        break;
                    }
                    Ok(n) => {
                        for p in d.push(&buf[..n]) {
                            if p[0] == 0x88 && p.len() >= 2 {
                                let (m, cv) = &*flow;
                                let mut f = m.lock().unwrap();
                                f.0 = f.0.saturating_sub(p[1] as u32);
                                cv.notify_all();
                            } else if p[0] == 0x80 && p.len() >= 4 {
                                if let Some(s) = waiters.lock().unwrap().remove(&(p[1], p[2])) {
                                    let _ = s.send((p[3] as i8, p[4..].to_vec()));
                                }
                            } else if tx.send(Up::Event(parse_event(&p), p)).is_err() {
                                return;
                            }
                        }
                    }
                    Err(e) if e.kind() == std::io::ErrorKind::TimedOut || e.kind() == std::io::ErrorKind::WouldBlock => {}
                    Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
                    Err(e) => {
                        eprintln!("opal-hci: read from the controller failed: {e} ({:?})", e.kind());
                        break;
                    }
                }
            }
            let _ = tx.send(Up::Closed);
        });
        let _ = c.send(&[]); // resynchronise: an empty packet
        (c, rx)
    }

    /// Writes one packet. A data request (UNITDATA.req, GROUP.req) first waits for a credit, so the
    /// controller's USB buffer never overflows; the caller is held back, as a full NIC queue would.
    pub fn send(&self, packet: &[u8]) -> std::io::Result<()> {
        if matches!(packet.first(), Some(0x40) | Some(0x41)) {
            let (m, cv) = &*self.flow;
            let mut f = m.lock().unwrap();
            while f.0 >= f.1 {
                let (g, t) = cv.wait_timeout(f, Duration::from_secs(1)).unwrap();
                f = g;
                if t.timed_out() && f.0 >= f.1 {
                    f.0 = 0; // a lost FLOW.ind would block forever: start again
                }
            }
            f.0 += 1;
        }
        let f = if packet.is_empty() { vec![0, 0] } else { frame(packet) };
        // No flush: on a serial port it is tcdrain, which waits until the controller has taken the bytes. That
        // costs a USB round trip per packet, and blocks for ever, whatever the write timeout, if the controller
        // stops reading. The credits are the flow control; a write that times out returns an error.
        let mut w = self.w.lock().unwrap();
        w.write_all(&f)
    }

    /// Runs a command; returns its status and result bytes.
    pub fn cmd(&self, opc: u8, params: &[u8], timeout: Duration) -> std::io::Result<(i8, Vec<u8>)> {
        let seq = self.seq.fetch_add(1, Ordering::Relaxed);
        let (tx, rx) = mpsc::channel();
        self.waiters.lock().unwrap().insert((opc, seq), tx);
        let mut p = vec![opc, seq];
        p.extend_from_slice(params);
        self.send(&p)?;
        rx.recv_timeout(timeout).map_err(|_| {
            self.waiters.lock().unwrap().remove(&(opc, seq));
            std::io::Error::new(std::io::ErrorKind::TimedOut, format!("no answer to command 0x{opc:02x}"))
        })
    }

    pub fn ok(&self, opc: u8, params: &[u8]) -> std::io::Result<Vec<u8>> {
        let (st, b) = self.cmd(opc, params, Duration::from_secs(3))?;
        if st != 0 {
            return Err(std::io::Error::other(format!("command 0x{opc:02x}: {}", status_str(st))));
        }
        Ok(b)
    }

    /// Every runtime setting of the controller, with its range and default.
    pub fn settings(&self) -> std::io::Result<Vec<Setting>> {
        let b = self.ok(op::CONFIG_GET, &[])?;
        let mut r = Rd::new(&b);
        let n = r.u8();
        let v: Vec<Setting> = (0..n).map(|_| parse_setting(&mut r)).collect();
        if r.bad {
            return Err(std::io::Error::other("malformed CONFIG.GET"));
        }
        Ok(v)
    }

    /// Sets one (`value` None: back to the default); returns the settings afterwards.
    pub fn set_setting(&self, id: u8, value: Option<i32>) -> std::io::Result<Vec<Setting>> {
        match value {
            Some(v) => {
                let mut p = vec![id];
                p.extend_from_slice(&v.to_le_bytes());
                self.ok(op::CONFIG_SET, &p)?;
            }
            None => {
                self.ok(op::CONFIG_RESET, &[id])?;
            }
        }
        self.settings()
    }

    pub fn info(&self) -> std::io::Result<Info> {
        let i = parse_info(&self.ok(op::INFO, &[])?).ok_or_else(|| std::io::Error::other("malformed INFO"))?;
        let (m, cv) = &*self.flow;
        let mut f = m.lock().unwrap();
        if f.1 != u32::MAX {
            f.1 = i.credits as u32;
            cv.notify_all();
        }
        Ok(i)
    }
}

// ------------------------------------------------------------------ discovery of controllers on USB

/// USB-Serial-JTAG ports of Espressif chips (VID 303a, PID 1001): (device path, USB serial number).
/// Every ESP32-S3/C6 board shows these IDs, so a caller confirms with INFO that it speaks OPAL.
pub fn usb_ports() -> Vec<(String, String)> {
    let mut v = Vec::new();
    let Ok(rd) = std::fs::read_dir("/sys/class/tty") else { return v };
    for e in rd.flatten() {
        let name = e.file_name().to_string_lossy().to_string();
        if !name.starts_with("ttyACM") {
            continue;
        }
        let base = e.path().join("device/..");
        let rd = |f: &str| std::fs::read_to_string(base.join(f)).map(|s| s.trim().to_string()).unwrap_or_default();
        if rd("idVendor") == "303a" && rd("idProduct") == "1001" {
            v.push((format!("/dev/{name}"), rd("serial")));
        }
    }
    v.sort();
    v
}

// ------------------------------------------------------------------ IP over OPAL addresses

/// IPv6 prefix of OPAL: fd4f:5041:4c00::/64 ("OPAL" in a ULA).
pub const V6_PREFIX: [u8; 8] = [0xfd, 0x4f, 0x50, 0x41, 0x4c, 0x00, 0x00, 0x00];

fn ip_hash(pub_key: &[u8; 32]) -> [u8; 32] {
    let mut h = Sha256::new();
    h.update(b"opal-ip");
    h.update(pub_key);
    h.finalize().into()
}

/// fd4f:5041:4c00::/64 + the first 64 bits of SHA-256("opal-ip" || pub).
pub fn ipv6_of(pub_key: &[u8; 32]) -> std::net::Ipv6Addr {
    let h = ip_hash(pub_key);
    let mut a = [0u8; 16];
    a[..8].copy_from_slice(&V6_PREFIX);
    a[8..].copy_from_slice(&h[..8]);
    std::net::Ipv6Addr::from(a)
}

/// fe80::/64 with the same interface identifier, so link-local traffic resolves like the rest.
pub fn ipv6_ll_of(pub_key: &[u8; 32]) -> std::net::Ipv6Addr {
    let mut a = ipv6_of(pub_key).octets();
    a[..8].copy_from_slice(&[0xfe, 0x80, 0, 0, 0, 0, 0, 0]);
    std::net::Ipv6Addr::from(a)
}

/// 10.0.0.0/8 + 24 bits of the same hash (bytes 8..11); the network and broadcast addresses are avoided.
pub fn ipv4_of(pub_key: &[u8; 32]) -> std::net::Ipv4Addr {
    let h = ip_hash(pub_key);
    let (mut b, c, mut d) = (h[8], h[9], h[10]);
    if b == 0 && c == 0 && d == 0 {
        d = 1;
    }
    if b == 255 && c == 255 && d == 255 {
        b = 254;
        d = 254;
    }
    std::net::Ipv4Addr::new(10, b, c, d)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cobs_roundtrip() {
        for n in [0usize, 1, 253, 254, 255, 600, 1600] {
            let v: Vec<u8> = (0..n).map(|i| (i * 7 % 5) as u8).collect();
            let e = cobs_encode(&v);
            assert!(!e.contains(&0));
            assert_eq!(cobs_decode(&e).unwrap(), v, "n={n}");
            let w: Vec<u8> = (0..n).map(|i| (i % 255 + 1) as u8).collect();
            assert_eq!(cobs_decode(&cobs_encode(&w)).unwrap(), w, "n={n} no zeros");
        }
    }

    #[test]
    fn deframer_skips_text() {
        let mut d = Deframer::default();
        let mut s = b"opal> log line\n".to_vec();
        s.extend(frame(&[0x81, 1, 0, 1]));
        s.extend(b"more text\n");
        s.extend(frame(&[0x82, 9]));
        let p = d.push(&s);
        assert_eq!(p, vec![vec![0x81, 1, 0, 1], vec![0x82, 9]]);
    }

    #[test]
    fn addresses() {
        let k = [7u8; 32];
        let v6 = ipv6_of(&k);
        assert_eq!(&v6.octets()[..8], &V6_PREFIX);
        assert_eq!(ipv4_of(&k).octets()[0], 10);
        assert_ne!(ipv6_of(&[8u8; 32]), v6);
        assert_eq!(svc_id("opal.chat"), u32::from_be_bytes(Sha256::digest(b"opal.chat")[..4].try_into().unwrap()));
    }
}
