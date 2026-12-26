//! opal: OPAL on this computer. With no argument, a terminal messenger for the dongles plugged in;
//! with a command, a CLI for the mesh (`opal get nodes`, `opal describe phone`, ...; see cli.rs).
//!
//!     opal [tui] [--name NAME] [SOCKET...]
//!     opal <command> [-d DEVICE] [-o table|wide|json]
//!
//! It talks to opald (one per dongle, see dist/), never to the USB port itself:
//!   * link layer, through opald's HCI socket (/run/opal/opal-XXXX.sock): neighbours, the names they
//!     advertise (services "opal.name", "opal.status"), radio on/off, privacy, firmware update;
//!   * application data, over IP on the opal-XXXX interface, like any other program:
//!       UDP 4242   messages: 0x01 text to one neighbour, 0x04 text to everyone (to ff02::1 on the
//!                  interface: one OPAL public group frame), 0x02 ping (seq u32, t_us u64), 0x03 pong (same)
//!       TCP 4243   files: name_len u16, name, size u64, then the bytes (big-endian)
//!     The Android app speaks the same protocol. Received files go to ~/Downloads/opal/.
//!
//! Keys: Tab next dongle · Up/Down choose the conversation · Enter send · Esc quit.
//! Commands: /ping [n] · /file PATH · /name X · /status X · /radio on|off · /privacy on|off [epoch_s] · /update FIRMWARE.bin

use std::collections::BTreeMap;
use std::io::{Read, Write};
use std::net::{Ipv6Addr, SocketAddr, SocketAddrV6, TcpListener, TcpStream, UdpSocket};
use std::sync::mpsc::{self, Receiver, Sender};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use anyhow::{Result, bail};
use opal_hci::{Addr, Controller, Event, Info, Up, addr_str, ipv6_ll_of, ipv6_of, op, status_str, svc_id};
use ratatui::crossterm::event::{self, Event as TermEvent, KeyCode, KeyEventKind, KeyModifiers};
use ratatui::layout::{Constraint, Direction, Layout, Rect};
use ratatui::style::{Color, Modifier, Style, Stylize};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, BorderType, List, ListItem, ListState, Paragraph, Tabs, Wrap};
use ratatui::{DefaultTerminal, Frame};

const MSG_PORT: u16 = 4242;
const FILE_PORT: u16 = 4243;
const T_TEXT: u8 = 1;
const T_PING: u8 = 2;
const T_PONG: u8 = 3;
const T_GROUP: u8 = 4;
const SVC_NAME: &str = "opal.name";
const SVC_STATUS: &str = "opal.status";
const SVC_HOST: &str = "opal.host";

fn clock() -> String {
    let now = SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default();
    static OFF: std::sync::OnceLock<i64> = std::sync::OnceLock::new();
    let off = *OFF.get_or_init(|| {
        std::process::Command::new("date")
            .arg("+%z")
            .output()
            .ok()
            .and_then(|o| String::from_utf8(o.stdout).ok())
            .and_then(|z| {
                let z = z.trim();
                let sign = if z.starts_with('-') { -1 } else { 1 };
                let h: i64 = z.get(1..3)?.parse().ok()?;
                let m: i64 = z.get(3..5)?.parse().ok()?;
                Some(sign * (h * 3600 + m * 60))
            })
            .unwrap_or(0)
    });
    let s = (now.as_secs() as i64 + off).rem_euclid(86400);
    format!("{:02}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
}

fn now_us() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default().as_micros() as u64
}

fn is_opal_ip(ip: &Ipv6Addr) -> bool {
    ip.segments()[..4] == [0xfd4f, 0x5041, 0x4c00, 0] || ip.segments()[0] == 0xfe80
}

// ------------------------------------------------------------------ events into the UI loop

struct FileEv {
    id: u64,
    done: u64,
    size: u64,
    name: String,
    from: Option<Ipv6Addr>,
    path: Option<String>,
    err: Option<String>,
    finished: bool,
}

enum Ev {
    Hci(usize, Up),
    Connected(usize, Controller, Info),
    Udp(SocketAddrV6, Vec<u8>),
    File(FileEv),
    Log(usize, Color, String),
}

// ------------------------------------------------------------------ model

#[derive(Clone, Default)]
struct Nbr {
    rssi: i8,
    away: Option<u8>,
    v6: Option<Ipv6Addr>,
    ll: Option<Ipv6Addr>,
    name: String,
    status: String,
    host: String,
}

impl Nbr {
    fn label(&self, a: &Addr) -> String {
        if !self.name.is_empty() {
            self.name.clone()
        } else if !self.host.is_empty() {
            self.host.clone()
        } else {
            addr_str(a)
        }
    }
}

struct Xfer {
    name: String,
    size: u64,
    done: u64,
    started: Instant,
    elapsed: Option<f64>,
    path: Option<String>,
    err: Option<String>,
}

struct Msg {
    at: String,
    peer: Option<Addr>, // None: everyone
    from: Option<Addr>, // None: me
    text: String,
    note: String,
    file: Option<u64>,
}

struct Node {
    sock: String,
    ifname: String,
    ifindex: u32,
    ctl: Option<Controller>,
    info: Option<Info>,
    v6: Option<Ipv6Addr>,
    ll: Option<Ipv6Addr>,
    nbrs: BTreeMap<Addr, Nbr>,
    msgs: Vec<Msg>,
    log: Vec<Line<'static>>,
    peer: Option<Addr>,
    radio_on: bool,
    pings: BTreeMap<u32, (Addr, u64)>,
    ping_seq: u32,
    ping_left: u32,
    ping_to: Option<Addr>,
    ping_next: Instant,
    name: String,
    my_status: String, // what /status advertises, again after a controller restart
    last_connect: Instant,
}

fn ifindex(name: &str) -> u32 {
    let c = std::ffi::CString::new(name).unwrap_or_default();
    unsafe { libc::if_nametoindex(c.as_ptr()) }
}

impl Node {
    fn new(sock: String) -> Node {
        let ifname = std::path::Path::new(&sock).file_stem().map(|s| s.to_string_lossy().to_string()).unwrap_or_default();
        Node {
            ifindex: ifindex(&ifname),
            sock,
            ifname,
            ctl: None,
            info: None,
            v6: None,
            ll: None,
            nbrs: BTreeMap::new(),
            msgs: Vec::new(),
            log: Vec::new(),
            peer: None,
            radio_on: true,
            pings: BTreeMap::new(),
            ping_seq: 0,
            ping_left: 0,
            ping_to: None,
            ping_next: Instant::now(),
            name: String::new(),
            my_status: String::new(),
            last_connect: Instant::now() - Duration::from_secs(10),
        }
    }

    fn log(&mut self, c: Color, t: String) {
        self.log.push(Line::from(vec![Span::raw(format!("{} ", clock())).dark_gray(), Span::styled(t, Style::new().fg(c))]));
        if self.log.len() > 500 {
            self.log.drain(..100);
        }
    }

    fn peer_name(&self, a: &Addr) -> String {
        self.nbrs.get(a).map(|n| n.label(a)).unwrap_or_else(|| addr_str(a))
    }

    fn peers(&self) -> Vec<Option<Addr>> {
        std::iter::once(None).chain(self.nbrs.keys().map(|a| Some(*a))).collect()
    }

    fn by_ip(&self, ip: &Ipv6Addr) -> Option<Addr> {
        self.nbrs.iter().find(|(_, n)| n.v6.as_ref() == Some(ip) || n.ll.as_ref() == Some(ip)).map(|(a, _)| *a)
    }

    fn is_me(&self, ip: &Ipv6Addr) -> bool {
        self.v6.as_ref() == Some(ip) || self.ll.as_ref() == Some(ip)
    }

    /// /set: lists the controller's runtime settings, or changes one (kept across reboots).
    fn set(&mut self, name: Option<&str>, value: Option<&str>) {
        let Some(c) = &self.ctl else {
            self.log(Color::Red, "set: opald not connected".into());
            return;
        };
        let list = match c.settings() {
            Ok(l) => l,
            Err(e) => return self.log(Color::Red, format!("set: {e}")),
        };
        let Some(name) = name else {
            for t in &list {
                let d = if t.value == t.default { String::new() } else { format!(", default {}", t.default) };
                let b = if t.after_reboot { ", after a reboot" } else { "" };
                self.log(Color::Cyan, format!("{} = {}  ({}..{}{d}{b})", t.name, t.value, t.min, t.max));
            }
            return;
        };
        let Some(t) = list.iter().find(|t| t.name == name || t.id.to_string() == name).cloned() else {
            let names: Vec<_> = list.iter().map(|t| t.name.as_str()).collect();
            return self.log(Color::Red, format!("set: unknown setting {name} ({})", names.join(", ")));
        };
        let v = match value {
            None => return self.log(Color::Cyan, format!("{} = {}  ({}..{}, default {})", t.name, t.value, t.min, t.max, t.default)),
            Some("default") | Some("reset") => None,
            Some(v) => match v.parse::<i32>() {
                Ok(v) => Some(v),
                Err(_) => return self.log(Color::Red, format!("set: {v} is not a number")),
            },
        };
        match c.set_setting(t.id, v) {
            Ok(l) => {
                let n = l.iter().find(|x| x.id == t.id).map(|x| x.value).unwrap_or_default();
                let b = if t.after_reboot { " (takes effect after a reboot)" } else { "" };
                self.log(Color::Yellow, format!("{} = {n}{b}", t.name));
            }
            Err(e) => self.log(Color::Red, format!("set {}: {e}", t.name)),
        }
    }

    fn cmd(&mut self, opc: u8, params: &[u8], what: &str) -> bool {
        let Some(c) = &self.ctl else {
            self.log(Color::Red, format!("{what}: opald not connected"));
            return false;
        };
        match c.cmd(opc, params, Duration::from_secs(3)) {
            Ok((0, _)) => true,
            Ok((st, _)) => {
                self.log(Color::Red, format!("{what}: {}", status_str(st)));
                false
            }
            Err(e) => {
                self.log(Color::Red, format!("{what}: {e}"));
                false
            }
        }
    }

    fn advertise(&mut self, svc: &str, value: &str) {
        let mut p = svc_id(svc).to_be_bytes().to_vec();
        if value.is_empty() {
            self.cmd(op::SVC_WITHDRAW, &p, svc);
        } else {
            let mut n = value.len().min(32);
            while !value.is_char_boundary(n) {
                n -= 1;
            }
            p.extend_from_slice(&value.as_bytes()[..n]);
            self.cmd(op::SVC_REGISTER, &p, svc);
        }
    }

    fn on_connected(&mut self, c: Controller, i: Info) {
        self.ctl = Some(c);
        self.v6 = Some(ipv6_of(&i.pub_key));
        self.ll = Some(ipv6_ll_of(&i.pub_key));
        self.ifindex = ifindex(&self.ifname);
        self.log(Color::Green, format!("{} · {} rev {} · firmware {}", self.ifname, i.chip, i.rev, i.firmware));
        self.log(Color::DarkGray, format!("me: {}", ipv6_of(&i.pub_key)));
        self.info = Some(i);
        for s in [SVC_NAME, SVC_STATUS, SVC_HOST] {
            self.cmd(op::SVC_SUBSCRIBE, &svc_id(s).to_be_bytes(), "subscribe");
        }
        let n = self.name.clone();
        self.advertise(SVC_NAME, &n);
        self.cmd(op::NBR_LIST, &[], "neighbours");
    }

    fn on_hci(&mut self, up: Up) {
        let ev = match up {
            Up::Event(e, _) => e,
            Up::Closed => {
                if self.ctl.take().is_some() {
                    self.log(Color::Red, "opald went away; reconnecting".into());
                }
                return;
            }
        };
        match ev {
            Event::Boot { .. } => {
                // the dongle restarted and forgot what we advertised
                self.log(Color::Yellow, "the dongle restarted; advertising again".into());
                let (n, st) = (self.name.clone(), self.my_status.clone());
                self.advertise(SVC_NAME, &n);
                if !st.is_empty() {
                    self.advertise(SVC_STATUS, &st);
                }
            }
            Event::Nbr(n) => {
                let e = self.nbrs.entry(n.addr).or_default();
                let newly = e.v6.is_none();
                e.rssi = n.rssi;
                e.v6 = Some(ipv6_of(&n.pub_key));
                e.ll = Some(ipv6_ll_of(&n.pub_key));
                match n.event {
                    opal_hci::NBR_AWAY => e.away = Some(n.away_ch),
                    opal_hci::NBR_BACK => e.away = None,
                    _ => {}
                }
                let label = e.label(&n.addr);
                match n.event {
                    opal_hci::NBR_NEW => self.log(Color::Green, format!("+ {label} discovered, {} dBm", n.rssi)),
                    opal_hci::NBR_LOST => {
                        self.nbrs.remove(&n.addr);
                        self.log(Color::Yellow, format!("− {label} lost"));
                        if self.peer == Some(n.addr) {
                            self.peer = None;
                        }
                    }
                    opal_hci::NBR_AWAY => self.log(Color::Yellow, format!("{label} away on channel {}", n.away_ch)),
                    opal_hci::NBR_BACK => self.log(Color::Green, format!("{label} back")),
                    opal_hci::NBR_PRESENT if newly => self.log(Color::DarkGray, format!("{label} in range, {} dBm", n.rssi)),
                    _ => {}
                }
            }
            Event::Svc { addr, services } => {
                let get = |n: &str| {
                    services.iter().find(|(id, _)| *id == svc_id(n)).map(|(_, d)| String::from_utf8_lossy(d).to_string()).unwrap_or_default()
                };
                let e = self.nbrs.entry(addr).or_default();
                let (old, name, status) = (e.name.clone(), get(SVC_NAME), get(SVC_STATUS));
                e.host = get(SVC_HOST);
                e.name = name.clone();
                let st_changed = e.status != status;
                e.status = status.clone();
                if !name.is_empty() && name != old {
                    self.log(Color::Cyan, format!("{} is “{name}”", addr_str(&addr)));
                }
                if st_changed && !status.is_empty() {
                    let l = self.peer_name(&addr);
                    self.log(Color::Cyan, format!("{l}: “{status}”"));
                }
            }
            Event::Chan { rendezvous, channel, peer, .. } => {
                let l = self.peer_name(&peer);
                if rendezvous {
                    self.log(Color::Magenta, format!("rendezvous with {l} on channel {channel}"));
                } else {
                    self.log(Color::Magenta, format!("back on channel {channel}"));
                }
            }
            _ => {}
        }
    }

    fn dst(&self, peer: &Option<Addr>) -> Option<SocketAddrV6> {
        match peer {
            None => Some(SocketAddrV6::new("ff02::1".parse().unwrap(), MSG_PORT, 0, self.ifindex)),
            Some(a) => self.nbrs.get(a).and_then(|n| n.v6).map(|ip| SocketAddrV6::new(ip, MSG_PORT, 0, 0)),
        }
    }

    fn send_text(&mut self, udp: &UdpSocket, text: &str) {
        let peer = self.peer;
        let note = match self.dst(&peer) {
            None => "no address yet".to_string(),
            Some(d) => {
                let mut p = vec![if peer.is_none() { T_GROUP } else { T_TEXT }];
                p.extend_from_slice(text.as_bytes());
                match udp.send_to(&p, d) {
                    Ok(_) => format!("UDP to {}", if peer.is_none() { "ff02::1 (public group frame)".into() } else { d.ip().to_string() }),
                    Err(e) => format!("✗ {e}"),
                }
            }
        };
        self.msgs.push(Msg { at: clock(), peer, from: None, text: text.into(), note, file: None });
    }

    fn tick(&mut self, udp: &UdpSocket, tx: &Sender<Ev>, idx: usize) {
        if self.ctl.is_none() && self.last_connect.elapsed() > Duration::from_secs(2) {
            self.last_connect = Instant::now();
            let (path, tx) = (self.sock.clone(), tx.clone());
            thread::spawn(move || connect(idx, path, tx));
        }
        if self.ping_left > 0 && Instant::now() >= self.ping_next {
            let Some(a) = self.ping_to else { return };
            self.ping_left -= 1;
            self.ping_next = Instant::now() + Duration::from_millis(300);
            self.ping_seq += 1;
            let t = now_us();
            let mut p = vec![T_PING];
            p.extend_from_slice(&self.ping_seq.to_be_bytes());
            p.extend_from_slice(&t.to_be_bytes());
            if let Some(d) = self.dst(&Some(a)) {
                let _ = udp.send_to(&p, d);
                self.pings.insert(self.ping_seq, (a, t));
            }
        }
    }

    fn command(&mut self, c: &str, udp: &UdpSocket, tx: &Sender<Ev>, idx: usize, next_id: &mut u64) {
        let mut it = c.split_whitespace();
        let cmd = it.next().unwrap_or("");
        let rest: Vec<&str> = it.collect();
        match cmd {
            "/ping" => {
                let Some(a) = self.peer else {
                    self.log(Color::Yellow, "choose a neighbour first (↑↓)".into());
                    return;
                };
                self.ping_left = rest.first().and_then(|n| n.parse().ok()).unwrap_or(5);
                self.ping_to = Some(a);
                self.ping_next = Instant::now();
                self.tick(udp, tx, idx);
            }
            "/file" => {
                let Some(a) = self.peer else {
                    self.log(Color::Yellow, "choose a neighbour first (↑↓)".into());
                    return;
                };
                let Some(ip) = self.nbrs.get(&a).and_then(|n| n.v6) else { return };
                let path = rest.join(" ").replacen('~', &std::env::var("HOME").unwrap_or_default(), 1);
                let Ok(meta) = std::fs::metadata(&path) else {
                    self.log(Color::Red, format!("cannot read {path}"));
                    return;
                };
                *next_id += 1;
                let id = *next_id;
                let name = std::path::Path::new(&path).file_name().map(|s| s.to_string_lossy().to_string()).unwrap_or_default();
                self.msgs.push(Msg { at: clock(), peer: Some(a), from: None, text: name.clone(), note: String::new(), file: Some(id) });
                let tx = tx.clone();
                let size = meta.len();
                thread::spawn(move || send_file(id, ip, path, name, size, tx));
            }
            "/name" => {
                self.name = rest.join(" ");
                let n = self.name.clone();
                self.advertise(SVC_NAME, &n);
                self.log(Color::Cyan, format!("advertising the name “{n}”"));
            }
            "/status" => {
                let s = rest.join(" ");
                self.my_status = s.clone();
                self.advertise(SVC_STATUS, &s);
                self.log(Color::Cyan, format!("status “{s}”"));
            }
            "/radio" => {
                let on = rest.first().is_none_or(|v| *v != "off");
                if self.cmd(op::RADIO, &[on as u8], "radio") {
                    self.radio_on = on;
                    self.log(Color::Yellow, format!("radio {}", if on { "on" } else { "off: silent and deaf" }));
                }
            }
            "/privacy" => {
                let on = rest.first().is_some_and(|v| *v == "on");
                let e: u32 = rest.get(1).and_then(|v| v.parse().ok()).unwrap_or(0);
                let mut p = vec![on as u8];
                p.extend_from_slice(&e.to_le_bytes());
                if self.cmd(op::PRIV_SET, &p, "privacy") {
                    self.log(Color::Yellow, format!("privacy {}: addresses follow the key", if on { "on" } else { "off" }));
                }
            }
            "/set" => self.set(rest.first().copied(), rest.get(1).copied()),
            "/update" => {
                let Some(c) = self.ctl.clone() else { return };
                let path = rest.join(" ");
                let tx = tx.clone();
                thread::spawn(move || update(idx, c, path, tx));
            }
            _ => self.log(Color::Yellow, "commands: /ping [n] /file PATH /name X /status X /radio on|off /privacy on|off /set [NAME [VALUE|default]] /update FW.bin".into()),
        }
    }
}

// ------------------------------------------------------------------ background work

fn connect(idx: usize, path: String, tx: Sender<Ev>) {
    let Ok((c, rx)) = Controller::open(&path) else { return };
    let Ok(info) = c.info() else { return };
    if c.ok(op::ATTACH, &[]).is_err() {
        return;
    }
    let _ = tx.send(Ev::Connected(idx, c, info));
    for up in rx {
        let closed = matches!(up, Up::Closed);
        if tx.send(Ev::Hci(idx, up)).is_err() || closed {
            return;
        }
    }
    let _ = tx.send(Ev::Hci(idx, Up::Closed));
}

fn send_file(id: u64, ip: Ipv6Addr, path: String, name: String, size: u64, tx: Sender<Ev>) {
    let ev = |done: u64, err: Option<String>, finished: bool| {
        let _ = tx.send(Ev::File(FileEv { id, done, size, name: name.clone(), from: None, path: None, err, finished }));
    };
    let run = || -> std::io::Result<u64> {
        let mut f = std::fs::File::open(&path)?;
        let mut s = TcpStream::connect_timeout(&SocketAddr::V6(SocketAddrV6::new(ip, FILE_PORT, 0, 0)), Duration::from_secs(5))?;
        let mut h = (name.len() as u16).to_be_bytes().to_vec();
        h.extend_from_slice(name.as_bytes());
        h.extend_from_slice(&size.to_be_bytes());
        s.write_all(&h)?;
        let mut buf = vec![0u8; 16384];
        let (mut done, mut last) = (0u64, Instant::now());
        loop {
            let n = f.read(&mut buf)?;
            if n == 0 {
                break;
            }
            s.write_all(&buf[..n])?;
            done += n as u64;
            if last.elapsed() > Duration::from_millis(150) {
                last = Instant::now();
                ev(done, None, false);
            }
        }
        s.shutdown(std::net::Shutdown::Write)?;
        let _ = s.read(&mut buf); // the receiver closes once it has everything
        Ok(done)
    };
    match run() {
        Ok(done) => ev(done, None, true),
        Err(e) => ev(0, Some(e.to_string()), true),
    }
}

fn receive_file(id: u64, mut s: TcpStream, tx: Sender<Ev>) {
    let from = match s.peer_addr() {
        Ok(SocketAddr::V6(a)) => Some(*a.ip()),
        _ => None,
    };
    let mut h = [0u8; 2];
    if s.read_exact(&mut h).is_err() {
        return;
    }
    let mut name = vec![0u8; u16::from_be_bytes(h) as usize];
    let mut sz = [0u8; 8];
    if s.read_exact(&mut name).is_err() || s.read_exact(&mut sz).is_err() {
        return;
    }
    let name: String = String::from_utf8_lossy(&name).chars().filter(|c| !matches!(c, '/' | '\\' | '\0')).collect();
    let name = if name.is_empty() || name.starts_with('.') { format!("file-{id}") } else { name };
    let size = u64::from_be_bytes(sz);
    let dir = format!("{}/Downloads/opal", std::env::var("HOME").unwrap_or_default());
    let _ = std::fs::create_dir_all(&dir);
    let path = format!("{dir}/{name}");
    let Ok(mut f) = std::fs::File::create(&path) else { return };
    let mut buf = vec![0u8; 16384];
    let (mut done, mut last) = (0u64, Instant::now());
    let ev = |done: u64, path: Option<String>, err: Option<String>, finished: bool| {
        let _ = tx.send(Ev::File(FileEv { id, done, size, name: name.clone(), from, path, err, finished }));
    };
    ev(0, None, None, false);
    while done < size {
        let n = match s.read(&mut buf) {
            Ok(0) | Err(_) => break,
            Ok(n) => n,
        };
        let _ = f.write_all(&buf[..n]);
        done += n as u64;
        if last.elapsed() > Duration::from_millis(150) {
            last = Instant::now();
            ev(done, None, None, false);
        }
    }
    let err = (done < size).then(|| format!("connection closed at {done} of {size} bytes"));
    ev(done, Some(path), err, true);
}

fn update(idx: usize, c: Controller, path: String, tx: Sender<Ev>) {
    let log = |col: Color, t: String| {
        let _ = tx.send(Ev::Log(idx, col, t));
    };
    let img = match std::fs::read(&path) {
        Ok(b) => b,
        Err(e) => return log(Color::Red, format!("update: {path}: {e}")),
    };
    use sha2::Digest;
    let sha: [u8; 32] = sha2::Sha256::digest(&img).into();
    log(Color::Yellow, format!("update: {} bytes, erasing the other slot", img.len()));
    let step = |opc: u8, p: &[u8], t: u64| -> std::result::Result<Vec<u8>, String> {
        match c.cmd(opc, p, Duration::from_secs(t)) {
            Ok((0, r)) => Ok(r),
            Ok((st, r)) if opc == op::OTA_DATA && r.len() >= 4 && st != 0 => Ok(r), // resend from `next`
            Ok((st, _)) => Err(status_str(st).to_string()),
            Err(e) => Err(e.to_string()),
        }
    };
    if let Err(e) = step(op::OTA_BEGIN, &(img.len() as u32).to_le_bytes(), 30) {
        return log(Color::Red, format!("update: {e}"));
    }
    let t0 = Instant::now();
    let (mut off, mut pct) = (0usize, 0);
    while off < img.len() {
        let end = (off + 1024).min(img.len());
        let mut p = (off as u32).to_le_bytes().to_vec();
        p.extend_from_slice(&img[off..end]);
        match step(op::OTA_DATA, &p, 3) {
            Ok(r) => off = u32::from_le_bytes(r[..4].try_into().unwrap()) as usize,
            Err(e) => return log(Color::Red, format!("update: {e}")),
        }
        if off * 10 / img.len() > pct {
            pct = off * 10 / img.len();
            log(Color::DarkGray, format!("update: {}%", pct * 10));
        }
    }
    if let Err(e) = step(op::OTA_END, &sha, 30) {
        return log(Color::Red, format!("update: {e}"));
    }
    log(Color::Green, format!("update: written and checked in {:.1} s; restarting the dongle", t0.elapsed().as_secs_f64()));
    let _ = c.cmd(op::REBOOT, &[], Duration::from_secs(2));
}

// ------------------------------------------------------------------ UI

struct App {
    nodes: Vec<Node>,
    cur: usize,
    input: String,
    xfers: BTreeMap<u64, Xfer>,
    next_id: u64,
}

fn rssi_bar(rssi: i8) -> (String, Color) {
    let lvl = ((rssi as i64 + 95).clamp(0, 60) / 12) as usize;
    let c = if rssi >= -60 { Color::Green } else if rssi >= -75 { Color::Yellow } else { Color::Red };
    ("▮".repeat(lvl) + &"▯".repeat(5 - lvl), c)
}

fn draw(f: &mut Frame, app: &App) {
    let rows = Layout::default()
        .direction(Direction::Vertical)
        .constraints([Constraint::Length(3), Constraint::Min(8), Constraint::Length(3)])
        .split(f.area());
    let titles: Vec<Line> = app
        .nodes
        .iter()
        .map(|n| {
            let chip = n.info.as_ref().map(|i| i.chip.as_str()).unwrap_or("…");
            let state = if n.ctl.is_some() { "" } else { " (offline)" };
            Line::from(format!(" {} · {} · {}{state} ", n.name, n.ifname, chip))
        })
        .collect();
    f.render_widget(
        Tabs::new(titles)
            .select(app.cur)
            .block(Block::bordered().border_type(BorderType::Rounded).title(" OPAL · dongles on this computer (Tab) ".bold()))
            .highlight_style(Style::new().fg(Color::Black).bg(Color::Cyan).add_modifier(Modifier::BOLD)),
        rows[0],
    );
    let cols = Layout::default()
        .direction(Direction::Horizontal)
        .constraints([Constraint::Percentage(30), Constraint::Percentage(40), Constraint::Percentage(30)])
        .split(rows[1]);
    let node = &app.nodes[app.cur];
    draw_nbrs(f, node, cols[0]);
    draw_chat(f, node, &app.xfers, cols[1]);
    draw_log(f, node, cols[2]);
    let hint = match &node.peer {
        None => "to everyone in range".to_string(),
        Some(a) => format!("to {}", node.peer_name(a)),
    };
    f.render_widget(
        Paragraph::new(Line::from(vec![Span::raw("› ").cyan().bold(), Span::raw(app.input.clone())])).block(
            Block::bordered().border_type(BorderType::Rounded).title(format!(" {hint} · /ping /file /name /status /radio /privacy /update · Esc quits ")),
        ),
        rows[2],
    );
    f.set_cursor_position((rows[2].x + 3 + app.input.chars().count() as u16, rows[2].y + 1));
}

fn draw_nbrs(f: &mut Frame, n: &Node, area: Rect) {
    let peers = n.peers();
    let items: Vec<ListItem> = peers
        .iter()
        .map(|p| {
            let Some(a) = p else {
                return ListItem::new(vec![Line::from(" ✱ Everyone".bold()), Line::from(format!("   {} in range", n.nbrs.len()).dark_gray())]);
            };
            let nb = &n.nbrs[a];
            let (bar, c) = rssi_bar(nb.rssi);
            let mut l2 = vec![Span::raw("   "), Span::styled(bar, Style::new().fg(c)), Span::raw(format!(" {} dBm", nb.rssi)).dark_gray()];
            if let Some(ch) = nb.away {
                l2.push(Span::raw(format!(" · away ch {ch}")).yellow());
            }
            let mut lines = vec![Line::from(vec![Span::raw(" ● ").fg(c), Span::raw(nb.label(a)).bold()]), Line::from(l2)];
            if let Some(ip) = nb.v6 {
                lines.push(Line::from(format!("   {ip}").dark_gray()));
            }
            if !nb.status.is_empty() {
                lines.push(Line::from(format!("   “{}”", nb.status).italic()));
            }
            ListItem::new(lines)
        })
        .collect();
    let mut st = ListState::default();
    st.select(peers.iter().position(|p| *p == n.peer));
    f.render_stateful_widget(
        List::new(items)
            .block(Block::bordered().border_type(BorderType::Rounded).title(" Neighbours (↑↓) "))
            .highlight_style(Style::new().bg(Color::Rgb(40, 60, 90))),
        area,
        &mut st,
    );
}

fn draw_chat(f: &mut Frame, n: &Node, xfers: &BTreeMap<u64, Xfer>, area: Rect) {
    let title = match &n.peer {
        None => " Everyone ".to_string(),
        Some(a) => format!(" Chat with {} ", n.peer_name(a)),
    };
    let mut lines: Vec<Line> = Vec::new();
    for m in n.msgs.iter().filter(|m| m.peer == n.peer) {
        let who = m.from.map(|a| n.peer_name(&a)).unwrap_or_else(|| "me".into());
        let x = m.file.and_then(|id| xfers.get(&id));
        let body = match x {
            Some(x) => Span::raw(format!("▣ {} · {:.1} KB", x.name, x.size as f64 / 1024.0)).bold(),
            None => Span::raw(m.text.clone()),
        };
        lines.push(Line::from(vec![
            Span::raw(format!("{} ", m.at)).dark_gray(),
            Span::styled(format!("{who}: "), Style::new().fg(if m.from.is_none() { Color::Cyan } else { Color::LightMagenta }).bold()),
            body,
        ]));
        if let Some(x) = x {
            let w = 24usize;
            let filled = if x.size == 0 { w } else { ((x.done * w as u64) / x.size) as usize }.min(w);
            let tail = match (&x.err, x.elapsed) {
                (Some(e), _) => format!(" ✗ {e}"),
                (None, Some(s)) => format!(" {:.2} s · {:.0} kbit/s over TCP", s, x.size as f64 * 8.0 / s / 1e3),
                (None, None) => format!(" {:.0} %", x.done as f64 * 100.0 / x.size.max(1) as f64),
            };
            lines.push(Line::from(vec![
                Span::raw("         "),
                Span::styled("█".repeat(filled), Style::new().fg(Color::Cyan)),
                Span::styled("░".repeat(w - filled), Style::new().fg(Color::DarkGray)),
                Span::raw(tail).dark_gray(),
            ]));
            if let Some(p) = &x.path {
                lines.push(Line::from(Span::raw(format!("         saved to {p}")).dark_gray()));
            }
        } else if !m.note.is_empty() {
            lines.push(Line::from(Span::raw(format!("         {}", m.note)).dark_gray()));
        }
    }
    let h = area.height.saturating_sub(2) as usize;
    let skip = lines.len().saturating_sub(h);
    f.render_widget(
        Paragraph::new(lines.into_iter().skip(skip).collect::<Vec<_>>())
            .wrap(Wrap { trim: false })
            .block(Block::bordered().border_type(BorderType::Rounded).title(title)),
        area,
    );
}

fn draw_log(f: &mut Frame, n: &Node, area: Rect) {
    let h = area.height.saturating_sub(2) as usize;
    let skip = n.log.len().saturating_sub(h);
    let ch = n.info.as_ref().map(|i| format!("channel {}", i.channel)).unwrap_or_default();
    f.render_widget(
        Paragraph::new(n.log.iter().skip(skip).cloned().collect::<Vec<_>>()).block(
            Block::bordered()
                .border_type(BorderType::Rounded)
                .title(format!(" Events · {ch}{} ", if n.radio_on { "" } else { " · RADIO OFF" })),
        ),
        area,
    );
}

fn on_udp(app: &mut App, udp: &UdpSocket, src: SocketAddrV6, d: Vec<u8>) {
    let ip = *src.ip();
    // the dongle whose neighbour sent it; failing that, the interface it came in on
    let idx = app
        .nodes
        .iter()
        .position(|n| n.by_ip(&ip).is_some() || n.is_me(&ip))
        .or_else(|| app.nodes.iter().position(|n| n.ifindex == src.scope_id() && src.scope_id() != 0));
    let Some(i) = idx else { return };
    let node = &mut app.nodes[i];
    if node.is_me(&ip) || d.is_empty() {
        return; // our own multicast, looped back
    }
    let from = node.by_ip(&ip);
    match d[0] {
        T_TEXT | T_GROUP => {
            let text = String::from_utf8_lossy(&d[1..]).to_string();
            let peer = if d[0] == T_GROUP { None } else { from };
            let rssi = from.and_then(|a| node.nbrs.get(&a)).map(|n| format!("{} dBm", n.rssi)).unwrap_or_default();
            node.msgs.push(Msg { at: clock(), peer, from, text, note: rssi, file: None });
        }
        T_PING if d.len() >= 13 => {
            let mut p = d.clone();
            p[0] = T_PONG;
            let _ = udp.send_to(&p, src);
        }
        T_PONG if d.len() >= 13 => {
            let seq = u32::from_be_bytes(d[1..5].try_into().unwrap());
            if let Some((a, t)) = node.pings.remove(&seq) {
                let rtt = (now_us().saturating_sub(t)) as f64 / 1000.0;
                let l = node.peer_name(&a);
                node.log(Color::Cyan, format!("pong from {l}: seq {seq}, {rtt:.1} ms round trip"));
            }
        }
        _ => {}
    }
}

fn on_file(app: &mut App, e: FileEv) {
    let new = !app.xfers.contains_key(&e.id);
    let x = app.xfers.entry(e.id).or_insert_with(|| Xfer {
        name: e.name.clone(),
        size: e.size,
        done: 0,
        started: Instant::now(),
        elapsed: None,
        path: None,
        err: None,
    });
    x.done = e.done;
    x.size = e.size;
    x.name = e.name;
    if e.finished {
        x.elapsed = Some(x.started.elapsed().as_secs_f64());
        x.path = e.path;
        x.err = e.err;
    }
    if new {
        if let Some(ip) = e.from {
            // an incoming file: show it in that neighbour's conversation
            if let Some(n) = app.nodes.iter_mut().find(|n| n.by_ip(&ip).is_some()) {
                let a = n.by_ip(&ip);
                n.msgs.push(Msg { at: clock(), peer: a, from: a, text: String::new(), note: String::new(), file: Some(e.id) });
            }
        }
    }
}

fn run(term: &mut DefaultTerminal, app: &mut App, rx: Receiver<Ev>, tx: Sender<Ev>, udp: UdpSocket) -> Result<()> {
    let mut last_draw = Instant::now() - Duration::from_secs(1);
    loop {
        let first = rx.recv_timeout(Duration::from_millis(10)).ok();
        for ev in first.into_iter().chain(std::iter::from_fn(|| rx.try_recv().ok())) {
            match ev {
                Ev::Connected(i, c, info) => app.nodes[i].on_connected(c, info),
                Ev::Hci(i, up) => app.nodes[i].on_hci(up),
                Ev::Udp(src, d) => on_udp(app, &udp, src, d),
                Ev::Log(i, c, t) => app.nodes[i].log(c, t),
                Ev::File(e) => on_file(app, e),
            }
        }
        for (i, n) in app.nodes.iter_mut().enumerate() {
            n.tick(&udp, &tx, i);
        }
        if last_draw.elapsed() > Duration::from_millis(50) {
            term.draw(|f| draw(f, app))?;
            last_draw = Instant::now();
        }
        while event::poll(Duration::ZERO)? {
            last_draw = Instant::now() - Duration::from_secs(1);
            let TermEvent::Key(k) = event::read()? else { continue };
            if k.kind != KeyEventKind::Press {
                continue;
            }
            let cur = app.cur;
            match k.code {
                KeyCode::Esc => return Ok(()),
                KeyCode::Char('c') if k.modifiers.contains(KeyModifiers::CONTROL) => return Ok(()),
                KeyCode::Tab => app.cur = (app.cur + 1) % app.nodes.len(),
                KeyCode::Up | KeyCode::Down => {
                    let node = &mut app.nodes[cur];
                    let peers = node.peers();
                    let i = peers.iter().position(|p| *p == node.peer).unwrap_or(0) as i64;
                    let d = if k.code == KeyCode::Up { -1 } else { 1 };
                    node.peer = peers[(i + d).rem_euclid(peers.len() as i64) as usize];
                }
                KeyCode::Enter => {
                    let t = std::mem::take(&mut app.input);
                    let t = t.trim();
                    if t.starts_with('/') {
                        let mut id = app.next_id;
                        app.nodes[cur].command(t, &udp, &tx, cur, &mut id);
                        app.next_id = id;
                    } else if !t.is_empty() {
                        app.nodes[cur].send_text(&udp, t);
                    }
                }
                KeyCode::Backspace => {
                    app.input.pop();
                }
                KeyCode::Char(c) => app.input.push(c),
                _ => {}
            }
        }
    }
}

fn sockets() -> Vec<String> {
    let mut v = Vec::new();
    let mut dirs = vec!["/run/opal".to_string()];
    if let Ok(x) = std::env::var("XDG_RUNTIME_DIR") {
        dirs.push(format!("{x}/opal"));
    }
    for d in dirs {
        if let Ok(rd) = std::fs::read_dir(&d) {
            for e in rd.flatten() {
                let p = e.path().to_string_lossy().to_string();
                if p.ends_with(".sock") {
                    v.push(p);
                }
            }
        }
    }
    v.sort();
    v
}

mod cli;

fn main() -> Result<()> {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    let tui = match args.first().map(|s| s.as_str()) {
        None => true,
        Some("tui") => {
            args.remove(0);
            true
        }
        Some(a) => a == "--name" || a.ends_with(".sock"),
    };
    if !tui {
        if let Err(e) = cli::run(args) {
            eprintln!("opal: {e:#}");
            std::process::exit(1);
        }
        return Ok(());
    }
    tui_main(args)
}

fn tui_main(mut args: Vec<String>) -> Result<()> {
    let mut name = None;
    if let Some(i) = args.iter().position(|a| a == "--name") {
        name = args.get(i + 1).cloned();
        args.drain(i..(i + 2).min(args.len()));
    }
    if args.first().is_some_and(|a| a == "-h" || a == "--help") {
        bail!("usage: opal [tui] [--name NAME] [SOCKET...]   with no SOCKET, every opald on this computer (/run/opal/*.sock)\n       opal --help   for the commands");
    }
    if args.is_empty() {
        args = sockets();
    }
    if args.is_empty() {
        bail!("no opald running (/run/opal/*.sock): install it with `sudo dist/install.sh`, then plug a dongle in");
    }
    let host = std::fs::read_to_string("/proc/sys/kernel/hostname").unwrap_or_default().trim().to_string();
    let many = args.len() > 1;
    let nodes: Vec<Node> = args
        .iter()
        .map(|s| {
            let mut n = Node::new(s.clone());
            let tail = n.ifname.trim_start_matches("opal-").to_string();
            n.name = match &name {
                Some(x) if !many => x.clone(),
                Some(x) => format!("{x}-{tail}"),
                None if many => format!("{host}-{tail}"),
                None => host.clone(),
            };
            n
        })
        .collect();

    let (tx, rx) = mpsc::channel();
    let udp = UdpSocket::bind(SocketAddrV6::new(Ipv6Addr::UNSPECIFIED, MSG_PORT, 0, 0))?;
    {
        let (u, tx) = (udp.try_clone()?, tx.clone());
        thread::spawn(move || {
            let mut b = vec![0u8; 2048];
            while let Ok((n, a)) = u.recv_from(&mut b) {
                if let SocketAddr::V6(a) = a {
                    if is_opal_ip(a.ip()) && tx.send(Ev::Udp(a, b[..n].to_vec())).is_err() {
                        return;
                    }
                }
            }
        });
    }
    {
        let l = TcpListener::bind(SocketAddrV6::new(Ipv6Addr::UNSPECIFIED, FILE_PORT, 0, 0))?;
        let tx = tx.clone();
        thread::spawn(move || {
            let mut id = 1u64 << 40;
            for s in l.incoming().flatten() {
                id += 1;
                if matches!(s.peer_addr(), Ok(SocketAddr::V6(a)) if is_opal_ip(a.ip())) {
                    let tx = tx.clone();
                    thread::spawn(move || receive_file(id, s, tx));
                }
            }
        });
    }
    let mut app = App { nodes, cur: 0, input: String::new(), xfers: BTreeMap::new(), next_id: 0 };
    let mut term = ratatui::init();
    let r = run(&mut term, &mut app, rx, tx, udp);
    ratatui::restore();
    r
}
