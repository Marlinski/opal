//! opal-tui: a terminal client for OPAL nodes plugged into this computer.
//!
//!     opal-tui                          every Espressif USB-Serial-JTAG port found (S3, C6)
//!     opal-tui PORT[=NAME] [PORT[=NAME]...]
//!
//! With no argument the nodes are found on USB (vendor 303a, product 1001) and named PC-XXXX after the
//! end of their USB serial number (the chip's MAC). Each PORT is an OPAL node's USB console (firmware/opal_node); NAME is the display name it publishes
//! (beacon attribute 1). The client speaks the node's JSON interface (`j <id> <op>`, see host_api.c) and
//! follows the Android app's conventions: attribute 1 = name, attribute 2 = status, unicast payload
//! 0x01 = ping, 0x02 = pong, 0x03 = file start, 0x04 = file chunk, anything else = UTF-8 text.
//! A file goes chunk by chunk (1200 B), each chunk waiting for its MAC ACK (stop-and-wait, 3 retries);
//! received files are saved in ~/Downloads/opal/.
//!
//! Keys: Tab next node · Up/Down choose the conversation · Enter send · Esc quit.
//! Commands: /ping [n] · /file PATH · /radio on|off · /share · /rdv [channel] [seconds] · /privacy on|off [epoch_s]
//!           /name X · /status X

use std::collections::{BTreeMap, HashMap};
use std::io::{Read, Write};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use anyhow::{Context, Result, bail};
use ratatui::crossterm::event::{self, Event as TermEvent, KeyCode, KeyEventKind, KeyModifiers};
use ratatui::layout::{Constraint, Direction, Layout, Rect};
use ratatui::style::{Color, Modifier, Style, Stylize};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, BorderType, List, ListItem, ListState, Paragraph, Tabs, Wrap};
use ratatui::{DefaultTerminal, Frame};
use serde_json::Value;

const ATTR_NAME: u64 = 1;
const ATTR_STATUS: u64 = 2;
const GROUP: &str = "*";
const CHUNK: usize = 1200;

// ------------------------------------------------------------------ helpers

fn hex(d: &[u8]) -> String {
    d.iter().map(|b| format!("{b:02x}")).collect()
}

fn unhex(s: &str) -> Vec<u8> {
    (0..s.len() / 2).filter_map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).ok()).collect()
}

fn clock() -> String {
    let now = SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default();
    // local time without a timezone crate: good enough for logs, the offset comes from `date`
    let off = local_offset_s();
    let s = (now.as_secs() as i64 + off).rem_euclid(86400);
    format!("{:02}:{:02}:{:02}.{:03}", s / 3600, s / 60 % 60, s % 60, now.subsec_millis())
}

fn local_offset_s() -> i64 {
    static OFF: std::sync::OnceLock<i64> = std::sync::OnceLock::new();
    *OFF.get_or_init(|| {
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
    })
}

// ------------------------------------------------------------------ USB link (one thread per node)

/// What a node thread sends to the UI.
enum Up {
    Json(usize, Value),
    Closed(usize, String),
}

struct Link {
    port: Arc<Mutex<Box<dyn serialport::SerialPort>>>,
    next_id: u64,
}

impl Link {
    fn open(idx: usize, path: &str, tx: Sender<Up>) -> Result<Link> {
        let mut p = serialport::new(path, 115200)
            .timeout(Duration::from_millis(50))
            .open()
            .with_context(|| format!("cannot open {path}"))?;
        // DTR/RTS drive the chip's reset; keep them released.
        let _ = p.write_data_terminal_ready(false);
        let _ = p.write_request_to_send(false);
        let mut reader = p.try_clone().context("cannot clone the port")?;
        let port = Arc::new(Mutex::new(p));
        thread::spawn(move || {
            let mut buf = [0u8; 4096];
            let mut line = Vec::new();
            loop {
                match reader.read(&mut buf) {
                    Ok(n) => {
                        for &b in &buf[..n] {
                            if b == b'\n' {
                                let s = String::from_utf8_lossy(&line).trim_end_matches('\r').to_string();
                                line.clear();
                                if let Some(k) = s.find('{') {
                                    if let Ok(v) = serde_json::from_str::<Value>(&s[k..]) {
                                        let _ = tx.send(Up::Json(idx, v));
                                        continue;
                                    }
                                }
                                // prompt, echo and logs: not part of the interface
                            } else if line.len() < 65536 {
                                line.push(b);
                            }
                        }
                    }
                    Err(e) if e.kind() == std::io::ErrorKind::TimedOut => {}
                    Err(e) => {
                        let _ = tx.send(Up::Closed(idx, e.to_string()));
                        return;
                    }
                }
            }
        });
        Ok(Link { port, next_id: 1 })
    }

    fn request(&mut self, op: &str) -> u64 {
        let id = self.next_id;
        self.next_id += 1;
        let line = format!("j {id} {op}\r\n");
        if let Ok(mut p) = self.port.lock() {
            let _ = p.write_all(line.as_bytes());
            let _ = p.flush();
        }
        id
    }
}

// ------------------------------------------------------------------ model

#[derive(Clone, Default)]
struct Nbr {
    addr: String,
    rssi: i64,
    age_ms: i64,
    attrs: BTreeMap<u64, String>,
    contact: Option<String>,
    away: Option<i64>,
}

impl Nbr {
    fn name(&self) -> String {
        self.attrs.get(&ATTR_NAME).cloned().or(self.contact.clone()).unwrap_or_else(|| self.addr.clone())
    }
}

#[derive(Clone, PartialEq)]
enum State {
    Sending,
    OnAir,
    Delivered(f64),
    NotAcked,
    Failed(String),
    Received(i64),
}

#[derive(Clone)]
struct FileView {
    name: String,
    size: usize,
    chunks: usize,
    done: usize,
    retries: u32,
    elapsed_ms: Option<f64>,
    path: Option<String>,
}

/// The file this node is sending (one at a time).
struct Xfer {
    peer: String,
    id: u32,
    data: Vec<u8>,
    name: String,
    mime: String,
    chunks: usize,
    next: i64, // -1 = the start frame
    handle: Option<u64>,
    sent_at: Instant,
    tries: u32,
    retries: u32,
    started: Instant,
    msg: usize,
}

struct Incoming {
    msg: usize,
    data: Vec<u8>,
    have: Vec<bool>,
    count: usize,
    started: Instant,
}

struct Msg {
    file: Option<FileView>,
    peer: String,
    from: Option<String>,
    out: bool,
    text: String,
    at: String,
    state: State,
    handle: Option<u64>,
    queued_us: i64,
}

enum Pending {
    Send(usize), // index in msgs
    Bcast(usize),
    Hello,
    Nbrs,
    Chunk,
    Other(String),
}

struct Node {
    path: String,
    want_name: String,
    link: Option<Link>,
    started: Instant,
    hello_sent: bool,
    chip: String,
    firmware: String,
    name: String,
    addr: String,
    channel: String,
    privacy: bool,
    nbrs: BTreeMap<String, Nbr>,
    msgs: Vec<Msg>,
    log: Vec<Line<'static>>,
    pending: HashMap<u64, Pending>,
    pings: HashMap<u32, Instant>,
    ping_seq: u32,
    peer: String,
    last_poll: Instant,
    xfer: Option<Xfer>,
    incoming: HashMap<(String, u32), Incoming>,
    radio_on: bool,
    /// ACKs that came back before the reply to their `send` (the first frame to a neighbour waits for the
    /// X25519 derivation inside `send`, and the radio can be faster than the USB reply)
    early_acks: HashMap<u64, (bool, i64)>,
}

impl Node {
    fn new(path: String, want_name: String) -> Node {
        Node {
            path,
            want_name,
            link: None,
            started: Instant::now(),
            hello_sent: false,
            chip: String::new(),
            firmware: String::new(),
            name: String::new(),
            addr: String::from("…"),
            channel: String::from("social"),
            privacy: false,
            nbrs: BTreeMap::new(),
            msgs: Vec::new(),
            log: Vec::new(),
            pending: HashMap::new(),
            pings: HashMap::new(),
            ping_seq: 0,
            peer: GROUP.into(),
            last_poll: Instant::now(),
            xfer: None,
            incoming: HashMap::new(),
            radio_on: true,
            early_acks: HashMap::new(),
        }
    }

    fn req(&mut self, op: &str, what: Pending) {
        if let Some(l) = self.link.as_mut() {
            let id = l.request(op);
            self.pending.insert(id, what);
        }
    }

    fn log(&mut self, color: Color, text: String) {
        self.log.push(Line::from(vec![Span::raw(format!("{} ", clock())).dark_gray(), Span::styled(text, Style::new().fg(color))]));
        if self.log.len() > 2000 {
            self.log.drain(0..500);
        }
    }

    fn peer_name(&self, addr: &str) -> String {
        self.nbrs.get(addr).map(|n| n.name()).unwrap_or_else(|| addr.to_string())
    }

    fn send_text(&mut self, text: &str) {
        let peer = self.peer.clone();
        self.msgs.push(Msg {
            file: None,
            peer: peer.clone(),
            from: None,
            out: true,
            text: text.into(),
            at: clock(),
            state: State::Sending,
            handle: None,
            queued_us: 0,
        });
        let i = self.msgs.len() - 1;
        let h = hex(text.as_bytes());
        if peer == GROUP {
            self.req(&format!("bcast {h}"), Pending::Bcast(i));
        } else {
            self.req(&format!("send {peer} {h}"), Pending::Send(i));
        }
    }

    fn ping(&mut self, count: u32) {
        if self.peer == GROUP {
            self.log(Color::Red, "ping: choose a neighbour first (Up/Down)".into());
            return;
        }
        let peer = self.peer.clone();
        for _ in 0..count {
            self.ping_seq += 1;
            let seq = self.ping_seq;
            let mut p = vec![1u8];
            p.extend_from_slice(&seq.to_be_bytes());
            self.pings.insert(seq, Instant::now());
            self.req(&format!("send {peer} {}", hex(&p)), Pending::Other("ping".into()));
        }
    }

    fn send_file(&mut self, path: &str) {
        let path = path.replace('~', &std::env::var("HOME").unwrap_or_default());
        let data = match std::fs::read(&path) {
            Ok(d) => d,
            Err(e) => return self.log(Color::Red, format!("file: {path}: {e}")),
        };
        if self.xfer.is_some() {
            return self.log(Color::Red, "file: a transfer is already running".into());
        }
        let name = std::path::Path::new(&path).file_name().map(|n| n.to_string_lossy().to_string()).unwrap_or("file".into());
        let mime = match name.rsplit('.').next().unwrap_or("").to_lowercase().as_str() {
            "jpg" | "jpeg" => "image/jpeg",
            "png" => "image/png",
            "webp" => "image/webp",
            "gif" => "image/gif",
            "txt" => "text/plain",
            _ => "application/octet-stream",
        }
        .to_string();
        let chunks = data.len().div_ceil(CHUNK);
        self.msgs.push(Msg {
            file: Some(FileView { name: name.clone(), size: data.len(), chunks, done: 0, retries: 0, elapsed_ms: None, path: Some(path) }),
            peer: self.peer.clone(),
            from: None,
            out: true,
            text: name.clone(),
            at: clock(),
            state: State::Sending,
            handle: None,
            queued_us: 0,
        });
        let id = (SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default().subsec_nanos()) ^ 0x5a5a_0000;
        self.xfer = Some(Xfer {
            peer: self.peer.clone(),
            id,
            data,
            name,
            mime,
            chunks,
            next: -1,
            handle: None,
            sent_at: Instant::now(),
            tries: 0,
            retries: 0,
            started: Instant::now(),
            msg: self.msgs.len() - 1,
        });
        self.xfer_send();
    }

    fn xfer_send(&mut self) {
        let Some(x) = self.xfer.as_mut() else { return };
        let mut p = Vec::with_capacity(CHUNK + 16);
        if x.next < 0 {
            p.push(3u8);
            p.extend_from_slice(&x.id.to_be_bytes());
            p.extend_from_slice(&(x.data.len() as u32).to_be_bytes());
            p.extend_from_slice(&(x.chunks as u16).to_be_bytes());
            p.push(x.mime.len() as u8);
            p.extend_from_slice(x.mime.as_bytes());
            p.extend_from_slice(x.name.as_bytes());
        } else {
            let i = x.next as usize;
            p.push(4u8);
            p.extend_from_slice(&x.id.to_be_bytes());
            p.extend_from_slice(&(i as u16).to_be_bytes());
            p.extend_from_slice(&x.data[i * CHUNK..((i + 1) * CHUNK).min(x.data.len())]);
        }
        x.handle = None;
        x.sent_at = Instant::now();
        let op = format!("send {} {}", x.peer, hex(&p));
        self.req(&op, Pending::Chunk);
    }

    fn xfer_acked(&mut self, ok: bool) {
        let Some(x) = self.xfer.as_mut() else { return };
        if !ok {
            x.tries += 1;
            x.retries += 1;
            if x.tries > 3 {
                let m = x.msg;
                self.xfer = None;
                self.msgs[m].state = State::NotAcked;
                return;
            }
        } else {
            x.tries = 0;
            x.next += 1;
        }
        let (m, done, chunks, retries, el) = (x.msg, x.next.max(0) as usize, x.chunks, x.retries, x.started.elapsed());
        if let Some(f) = self.msgs[m].file.as_mut() {
            f.done = done;
            f.retries = retries;
        }
        if done >= chunks {
            let ms = el.as_secs_f64() * 1e3;
            if let Some(f) = self.msgs[m].file.as_mut() {
                f.elapsed_ms = Some(ms);
            }
            self.msgs[m].state = State::Delivered(ms);
            let (name, size) = self.msgs[m].file.as_ref().map(|f| (f.name.clone(), f.size)).unwrap_or_default();
            self.xfer = None;
            self.log(Color::Green, format!("FILE    {name} sent: {size} B in {:.2} s ({:.0} kbit/s)", ms / 1e3, size as f64 * 8.0 / ms));
        } else {
            self.msgs[m].state = State::OnAir;
            self.xfer_send();
        }
    }

    fn file_start(&mut self, src: &str, d: &[u8]) {
        let id = u32::from_be_bytes([d[1], d[2], d[3], d[4]]);
        let size = u32::from_be_bytes([d[5], d[6], d[7], d[8]]) as usize;
        let chunks = u16::from_be_bytes([d[9], d[10]]) as usize;
        let ml = d[11] as usize;
        if size == 0 || size > 4_000_000 || d.len() < 12 + ml {
            return;
        }
        let name = String::from_utf8_lossy(&d[12 + ml..]).replace('/', "_");
        self.msgs.push(Msg {
            file: Some(FileView { name: name.clone(), size, chunks, done: 0, retries: 0, elapsed_ms: None, path: None }),
            peer: src.into(),
            from: Some(src.into()),
            out: false,
            text: name.clone(),
            at: clock(),
            state: State::Received(0),
            handle: None,
            queued_us: 0,
        });
        self.incoming.insert(
            (src.into(), id),
            Incoming { msg: self.msgs.len() - 1, data: vec![0; size], have: vec![false; chunks], count: 0, started: Instant::now() },
        );
        let n = self.peer_name(src);
        self.log(Color::Cyan, format!("FILE    {n} is sending {name} ({size} B, {chunks} frames)"));
    }

    fn file_chunk(&mut self, src: &str, d: &[u8]) {
        let id = u32::from_be_bytes([d[1], d[2], d[3], d[4]]);
        let idx = u16::from_be_bytes([d[5], d[6]]) as usize;
        let key = (src.to_string(), id);
        let Some(inc) = self.incoming.get_mut(&key) else { return };
        if idx >= inc.have.len() || inc.have[idx] {
            return;
        }
        let off = idx * CHUNK;
        let n = (d.len() - 7).min(inc.data.len().saturating_sub(off));
        inc.data[off..off + n].copy_from_slice(&d[7..7 + n]);
        inc.have[idx] = true;
        inc.count += 1;
        let (m, count, total) = (inc.msg, inc.count, inc.have.len());
        if let Some(f) = self.msgs[m].file.as_mut() {
            f.done = count;
        }
        if count == total {
            let inc = self.incoming.remove(&key).unwrap();
            let ms = inc.started.elapsed().as_secs_f64() * 1e3;
            let dir = format!("{}/Downloads/opal", std::env::var("HOME").unwrap_or_default());
            let _ = std::fs::create_dir_all(&dir);
            let name = self.msgs[m].file.as_ref().map(|f| f.name.clone()).unwrap_or_default();
            let path = format!("{dir}/{name}");
            let saved = std::fs::write(&path, &inc.data).is_ok();
            if let Some(f) = self.msgs[m].file.as_mut() {
                f.elapsed_ms = Some(ms);
                f.path = saved.then(|| path.clone());
            }
            let shown = path.replacen(&std::env::var("HOME").unwrap_or_default(), "~", 1);
            if let Some(f) = self.msgs[m].file.as_mut() {
                f.path = saved.then(|| shown.clone());
            }
            self.log(Color::Green, format!("FILE    received {name}: {} B in {:.2} s → {shown}", inc.data.len(), ms / 1e3));
        }
    }

    fn on_reply(&mut self, id: u64, v: &Value) {
        let ok = v["ok"].as_bool().unwrap_or(false);
        let err = v["err"].as_str().unwrap_or("error").to_string();
        match self.pending.remove(&id) {
            Some(Pending::Hello) if ok => {
                self.chip = v["chip"].as_str().unwrap_or("").into();
                self.firmware = v["firmware"].as_str().unwrap_or("").into();
                self.name = v["name"].as_str().unwrap_or("").into();
                self.addr = v["addr"].as_str().unwrap_or("").into();
                self.privacy = v["privacy"].as_bool().unwrap_or(false);
                let s = format!("connected: {} {} · {} · firmware {}", self.chip, self.name, self.addr, self.firmware);
                self.log(Color::Green, s);
            }
            Some(Pending::Nbrs) if ok => {
                let mut seen = Vec::new();
                for n in v["nbrs"].as_array().cloned().unwrap_or_default() {
                    let nb = parse_nbr(&n);
                    seen.push(nb.addr.clone());
                    let attrs = self.nbrs.get(&nb.addr).map(|o| o.attrs.clone()).unwrap_or_default();
                    let mut nb2 = nb;
                    for (k, val) in attrs {
                        nb2.attrs.entry(k).or_insert(val);
                    }
                    self.nbrs.insert(nb2.addr.clone(), nb2);
                }
                self.nbrs.retain(|k, _| seen.contains(k));
            }
            Some(Pending::Send(i)) => {
                if let Some(m) = self.msgs.get_mut(i) {
                    if ok {
                        m.state = State::OnAir;
                        m.handle = v["h"].as_u64();
                        m.queued_us = v["t_us"].as_i64().unwrap_or(0);
                        if let Some((d, t)) = m.handle.and_then(|h| self.early_acks.remove(&h)) {
                            m.state = if d { State::Delivered((t - m.queued_us) as f64 / 1000.0) } else { State::NotAcked };
                        }
                    } else {
                        m.state = State::Failed(err);
                    }
                }
            }
            Some(Pending::Chunk) => {
                if let Some(x) = self.xfer.as_mut() {
                    if ok {
                        x.handle = v["h"].as_u64();
                        x.sent_at = Instant::now();
                        if let Some((d, _)) = x.handle.and_then(|h| self.early_acks.remove(&h)) {
                            self.xfer_acked(d);
                        }
                    } else {
                        let m = x.msg;
                        self.xfer = None;
                        self.msgs[m].state = State::Failed(err);
                    }
                }
            }
            Some(Pending::Bcast(i)) => {
                if let Some(m) = self.msgs.get_mut(i) {
                    m.state = if ok { State::OnAir } else { State::Failed(err) };
                }
            }
            Some(Pending::Other(what)) if !ok => self.log(Color::Red, format!("{what}: {err}")),
            Some(Pending::Other(what)) if what != "ping" && what != "pong" && what != "attr" && what != "time" => {
                self.log(Color::Cyan, format!("{what}: done"))
            }
            Some(_) if !ok => self.log(Color::Red, format!("error: {err}")),
            _ => {}
        }
    }

    fn on_event(&mut self, v: &Value) {
        match v["ev"].as_str().unwrap_or("") {
            "nbr" => {
                let nb = parse_nbr(v);
                let kind = v["kind"].as_str().unwrap_or("");
                let name = self.peer_name(&nb.addr);
                match kind {
                    "lost" => {
                        self.nbrs.remove(&nb.addr);
                        self.log(Color::Red, format!("LOST    {name}"));
                    }
                    _ => {
                        let mut merged = nb.clone();
                        if let Some(old) = self.nbrs.get(&nb.addr) {
                            for (k, val) in &old.attrs {
                                merged.attrs.entry(*k).or_insert(val.clone());
                            }
                        }
                        self.nbrs.insert(nb.addr.clone(), merged);
                        if kind == "new" {
                            self.log(Color::Green, format!("NEW     {} {} dBm", nb.addr, nb.rssi));
                        } else if kind != "updated" {
                            self.log(Color::Yellow, format!("{:<7} {name}", kind.to_uppercase()));
                        }
                    }
                }
            }
            "attr" => {
                let src = v["src"].as_str().unwrap_or("").to_string();
                let t = v["type"].as_u64().unwrap_or(0);
                let val = String::from_utf8_lossy(&unhex(v["hex"].as_str().unwrap_or(""))).to_string();
                if let Some(n) = self.nbrs.get_mut(&src) {
                    if val.is_empty() {
                        n.attrs.remove(&t);
                    } else {
                        n.attrs.insert(t, val.clone());
                    }
                }
                let what = match t {
                    ATTR_NAME => "name",
                    ATTR_STATUS => "status",
                    _ => "attribute",
                };
                self.log(Color::Blue, format!("ATTR    {src} {what} = {val:?}"));
            }
            "rx" => {
                let src = v["src"].as_str().unwrap_or("").to_string();
                let d = unhex(v["hex"].as_str().unwrap_or(""));
                let rssi = v["rssi"].as_i64().unwrap_or(0);
                if d.len() == 5 && d[0] == 1 {
                    let mut p = vec![2u8];
                    p.extend_from_slice(&d[1..]);
                    self.req(&format!("send {src} {}", hex(&p)), Pending::Other("pong".into()));
                    let n = self.peer_name(&src);
                    self.log(Color::DarkGray, format!("ping from {n}, answered"));
                } else if d.len() == 5 && d[0] == 2 {
                    let seq = u32::from_be_bytes([d[1], d[2], d[3], d[4]]);
                    if let Some(t0) = self.pings.remove(&seq) {
                        let n = self.peer_name(&src);
                        self.log(Color::Magenta, format!("PONG    {n} #{seq}: {:.1} ms round trip", t0.elapsed().as_secs_f64() * 1e3));
                    }
                } else if d.len() >= 12 && d[0] == 3 {
                    self.file_start(&src, &d);
                } else if d.len() >= 7 && d[0] == 4 {
                    self.file_chunk(&src, &d);
                } else {
                    self.msgs.push(Msg {
                        file: None,
                        peer: src.clone(),
                        from: Some(src),
                        out: false,
                        text: String::from_utf8_lossy(&d).into(),
                        at: clock(),
                        state: State::Received(rssi),
                        handle: None,
                        queued_us: 0,
                    });
                }
            }
            "group" => {
                let src = v["src"].as_str().unwrap_or("").to_string();
                self.msgs.push(Msg {
                    file: None,
                    peer: GROUP.into(),
                    from: Some(src),
                    out: false,
                    text: String::from_utf8_lossy(&unhex(v["hex"].as_str().unwrap_or(""))).into(),
                    at: clock(),
                    state: State::Received(v["rssi"].as_i64().unwrap_or(0)),
                    handle: None,
                    queued_us: 0,
                });
            }
            "ack" => {
                let h = v["h"].as_u64();
                let t = v["t_us"].as_i64().unwrap_or(0);
                let ok = v["delivered"].as_bool().unwrap_or(false);
                if self.xfer.as_ref().is_some_and(|x| x.handle.is_some() && x.handle == h) {
                    self.xfer_acked(ok);
                    return;
                }
                if let Some(m) = self.msgs.iter_mut().rev().find(|m| m.out && m.handle.is_some() && m.handle == h) {
                    m.state = if ok { State::Delivered((t - m.queued_us) as f64 / 1000.0) } else { State::NotAcked };
                } else if let Some(h) = h {
                    if self.early_acks.len() > 256 {
                        self.early_acks.clear();
                    }
                    self.early_acks.insert(h, (ok, t));
                }
            }
            "chan" => {
                self.channel = if v["state"] == "rendezvous" {
                    format!("rendezvous ch {} ({} s)", v["channel"], v["lease_ms"].as_i64().unwrap_or(0) / 1000)
                } else {
                    "social".into()
                };
                let c = self.channel.clone();
                self.log(Color::Yellow, format!("CHANNEL {c}"));
            }
            "contact" => {
                let s = format!("CONTACT {} shared its recognition key", v["name"].as_str().unwrap_or(""));
                self.log(Color::Cyan, s);
            }
            _ => {}
        }
    }

    fn command(&mut self, cmd: &str) {
        let mut it = cmd.split_whitespace();
        let head = it.next().unwrap_or("");
        let rest: Vec<&str> = it.collect();
        let peer = self.peer.clone();
        match head {
            "/ping" => self.ping(rest.first().and_then(|s| s.parse().ok()).unwrap_or(10)),
            "/file" if peer != GROUP && !rest.is_empty() => self.send_file(&rest.join(" ")),
            "/radio" if !rest.is_empty() => {
                let on = rest[0] == "on";
                self.radio_on = on;
                self.req(&format!("radio {}", if on { "on" } else { "off" }), Pending::Other(format!("radio {}", rest[0])));
            }
            "/share" if peer != GROUP => self.req(&format!("share {peer}"), Pending::Other("share key".into())),
            "/rdv" if peer != GROUP => {
                let ch = rest.first().copied().unwrap_or("11");
                let s = rest.get(1).copied().unwrap_or("10");
                self.req(&format!("rdv {peer} {ch} {s}"), Pending::Other(format!("rendezvous on ch {ch}")));
            }
            "/privacy" => {
                let on = rest.first().copied().unwrap_or("on");
                let e = rest.get(1).copied().unwrap_or("60");
                let op = if on == "on" { format!("privacy on {e}") } else { "privacy off".into() };
                self.req(&op, Pending::Other(format!("privacy {on}")));
                self.req("hello", Pending::Hello);
            }
            "/name" | "/status" if !rest.is_empty() => {
                let t = if head == "/name" { ATTR_NAME } else { ATTR_STATUS };
                let v = rest.join(" ");
                self.req(&format!("attr {t} {}", hex(&v.as_bytes()[..v.len().min(32)])), Pending::Other(head[1..].into()));
            }
            _ => self.log(Color::Red, format!("unknown command or no neighbour selected: {cmd}")),
        }
    }

    fn tick(&mut self) {
        if !self.hello_sent && self.started.elapsed() > Duration::from_millis(2500) {
            // opening the port resets the board: wait for it to boot, then take over
            self.hello_sent = true;
            self.req("hello", Pending::Hello);
            let now = SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default().as_secs();
            self.req(&format!("time {now}"), Pending::Other("time".into()));
            let n = self.want_name.clone();
            self.req(&format!("attr {ATTR_NAME} {}", hex(n.as_bytes())), Pending::Other("attr".into()));
        }
        if self.xfer.as_ref().is_some_and(|x| x.handle.is_some() && x.sent_at.elapsed() > Duration::from_secs(3)) {
            self.xfer_acked(false);
        }
        if self.hello_sent && self.last_poll.elapsed() > Duration::from_secs(1) {
            self.last_poll = Instant::now();
            self.req("nbrs", Pending::Nbrs);
        }
    }

    fn peers(&self) -> Vec<String> {
        let mut v = vec![GROUP.to_string()];
        v.extend(self.nbrs.keys().cloned());
        v
    }
}

fn parse_nbr(v: &Value) -> Nbr {
    let mut attrs = BTreeMap::new();
    if let Some(a) = v["attrs"].as_object() {
        for (k, val) in a {
            if let (Ok(t), Some(h)) = (k.parse::<u64>(), val.as_str()) {
                attrs.insert(t, String::from_utf8_lossy(&unhex(h)).to_string());
            }
        }
    }
    Nbr {
        addr: v["addr"].as_str().unwrap_or("").into(),
        rssi: v["rssi"].as_i64().unwrap_or(0),
        age_ms: v["age_ms"].as_i64().unwrap_or(0),
        attrs,
        contact: v["contact"].as_str().map(String::from),
        away: v["away_ch"].as_i64(),
    }
}

// ------------------------------------------------------------------ UI

struct App {
    nodes: Vec<Node>,
    cur: usize,
    input: String,
    rx: Receiver<Up>,
}

fn rssi_bar(rssi: i64) -> (String, Color) {
    let lvl = ((rssi + 95).clamp(0, 60) / 12) as usize; // 0..5
    let c = if rssi >= -60 { Color::Green } else if rssi >= -75 { Color::Yellow } else { Color::Red };
    ("▮".repeat(lvl) + &"▯".repeat(5 - lvl), c)
}

fn draw(f: &mut Frame, app: &mut App) {
    let area = f.area();
    let rows = Layout::default()
        .direction(Direction::Vertical)
        .constraints([Constraint::Length(3), Constraint::Min(8), Constraint::Length(3)])
        .split(area);

    // header: one tab per node
    let titles: Vec<Line> = app
        .nodes
        .iter()
        .map(|n| {
            let nm = if n.want_name.is_empty() { n.name.clone() } else { n.want_name.clone() };
            Line::from(format!(" {nm} · {} {} ", n.chip, n.addr))
        })
        .collect();
    let tabs = Tabs::new(titles)
        .select(app.cur)
        .block(Block::bordered().border_type(BorderType::Rounded).title(" OPAL · nodes on this computer (Tab) ".bold()))
        .highlight_style(Style::new().fg(Color::Black).bg(Color::Cyan).add_modifier(Modifier::BOLD));
    f.render_widget(tabs, rows[0]);

    let cols = Layout::default()
        .direction(Direction::Horizontal)
        .constraints([Constraint::Percentage(30), Constraint::Percentage(38), Constraint::Percentage(32)])
        .split(rows[1]);
    let node = &app.nodes[app.cur];
    draw_nbrs(f, node, cols[0]);
    draw_chat(f, node, cols[1]);
    draw_log(f, node, cols[2]);

    let hint = if node.peer == GROUP {
        "message everyone in range".to_string()
    } else {
        format!("encrypted message to {}", node.peer_name(&node.peer))
    };
    let inp = Paragraph::new(Line::from(vec![Span::raw("› ").cyan().bold(), Span::raw(app.input.clone())])).block(
        Block::bordered()
            .border_type(BorderType::Rounded)
            .title(format!(" {hint} · /ping /file /radio /share /rdv /privacy /name /status · Esc quits ")),
    );
    f.render_widget(inp, rows[2]);
    f.set_cursor_position((rows[2].x + 3 + app.input.chars().count() as u16, rows[2].y + 1));
}

fn draw_nbrs(f: &mut Frame, n: &Node, area: Rect) {
    let peers = n.peers();
    let items: Vec<ListItem> = peers
        .iter()
        .map(|p| {
            if p == GROUP {
                return ListItem::new(vec![
                    Line::from(" ✱ Everyone (group)".bold()),
                    Line::from(format!("   {} in range", n.nbrs.len()).dark_gray()),
                ]);
            }
            let nb = &n.nbrs[p];
            let (bar, c) = rssi_bar(nb.rssi);
            let mut l2 = vec![
                Span::raw("   "),
                Span::styled(bar, Style::new().fg(c)),
                Span::raw(format!(" {} dBm · {:.1} s", nb.rssi, nb.age_ms as f64 / 1000.0)).dark_gray(),
            ];
            if let Some(ch) = nb.away {
                l2.push(Span::raw(format!(" · away ch {ch}")).yellow());
            }
            let mut lines = vec![Line::from(vec![Span::raw(" ● ").fg(c), Span::raw(nb.name()).bold()]), Line::from(l2)];
            lines.push(Line::from(format!("   {}", nb.addr).dark_gray()));
            if let Some(s) = nb.attrs.get(&ATTR_STATUS) {
                lines.push(Line::from(format!("   “{s}”").italic()));
            }
            ListItem::new(lines)
        })
        .collect();
    let mut st = ListState::default();
    st.select(peers.iter().position(|p| *p == n.peer));
    let list = List::new(items)
        .block(Block::bordered().border_type(BorderType::Rounded).title(" Neighbours (↑↓) "))
        .highlight_style(Style::new().bg(Color::Rgb(40, 60, 90)));
    f.render_stateful_widget(list, area, &mut st);
}

fn draw_chat(f: &mut Frame, n: &Node, area: Rect) {
    let title = if n.peer == GROUP { " Group chat ".to_string() } else { format!(" Chat with {} ", n.peer_name(&n.peer)) };
    let mut lines: Vec<Line> = Vec::new();
    for m in n.msgs.iter().filter(|m| m.peer == n.peer) {
        let who = if m.out { "me".to_string() } else { m.from.as_deref().map(|a| n.peer_name(a)).unwrap_or_default() };
        let (status, sc) = match &m.state {
            State::Sending => ("sending".to_string(), Color::DarkGray),
            State::OnAir => (if m.peer == GROUP { "sent, no ACK for groups".into() } else { "on air".into() }, Color::DarkGray),
            State::Delivered(ms) => (format!("✓ delivered in {ms:.1} ms"), Color::Green),
            State::NotAcked => ("✗ not acknowledged".into(), Color::Red),
            State::Failed(e) => (format!("✗ {e}"), Color::Red),
            State::Received(r) => (format!("{r} dBm"), Color::DarkGray),
        };
        let body = match &m.file {
            None => Span::raw(m.text.clone()),
            Some(f) => Span::raw(format!("▣ {} · {:.1} KB", f.name, f.size as f64 / 1024.0)).bold(),
        };
        lines.push(Line::from(vec![
            Span::raw(format!("{} ", &m.at[..8])).dark_gray(),
            Span::styled(format!("{who}: "), Style::new().fg(if m.out { Color::Cyan } else { Color::LightMagenta }).bold()),
            body,
        ]));
        if let Some(f) = &m.file {
            let w = 24usize;
            let filled = if f.chunks == 0 { 0 } else { f.done * w / f.chunks };
            let tail = match f.elapsed_ms {
                Some(ms) => format!(" {:.2} s · {:.0} kbit/s{}", ms / 1e3, f.size as f64 * 8.0 / ms,
                    if f.retries > 0 { format!(" · {} retries", f.retries) } else { String::new() }),
                None => format!(" {}/{} frames", f.done, f.chunks),
            };
            lines.push(Line::from(vec![
                Span::raw("         "),
                Span::styled("█".repeat(filled), Style::new().fg(Color::Cyan)),
                Span::styled("░".repeat(w - filled), Style::new().fg(Color::DarkGray)),
                Span::raw(tail).dark_gray(),
            ]));
            if !m.out {
                if let Some(p) = &f.path {
                    lines.push(Line::from(Span::raw(format!("         saved to {p}")).dark_gray()));
                }
                continue;
            }
        }
        lines.push(Line::from(Span::styled(format!("         {status}"), Style::new().fg(sc))));
    }
    let h = area.height.saturating_sub(2) as usize;
    let skip = lines.len().saturating_sub(h);
    let p = Paragraph::new(lines.into_iter().skip(skip).collect::<Vec<_>>())
        .wrap(Wrap { trim: false })
        .block(Block::bordered().border_type(BorderType::Rounded).title(title));
    f.render_widget(p, area);
}

fn draw_log(f: &mut Frame, n: &Node, area: Rect) {
    let h = area.height.saturating_sub(2) as usize;
    let skip = n.log.len().saturating_sub(h);
    let p = Paragraph::new(n.log.iter().skip(skip).cloned().collect::<Vec<_>>())
        .block(Block::bordered().border_type(BorderType::Rounded).title(format!(" Events · {}{} ", n.channel, if n.radio_on { "" } else { " · RADIO OFF" })));
    f.render_widget(p, area);
}

fn run(term: &mut DefaultTerminal, app: &mut App) -> Result<()> {
    let mut last_draw = Instant::now() - Duration::from_secs(1);
    loop {
        // USB first: wait up to 5 ms for a line, then take everything queued. A file transfer is a chain
        // of request -> reply -> ACK, so this loop's reaction time is its per-frame cost.
        let first = app.rx.recv_timeout(Duration::from_millis(5)).ok();
        for up in first.into_iter().chain(std::iter::from_fn(|| app.rx.try_recv().ok())) {
            match up {
                Up::Json(i, v) => {
                    if let Some(id) = v.get("id").and_then(|x| x.as_u64()) {
                        app.nodes[i].on_reply(id, &v);
                    } else if v.get("ev").is_some() {
                        app.nodes[i].on_event(&v);
                    }
                }
                Up::Closed(i, e) => {
                    app.nodes[i].link = None;
                    app.nodes[i].log(Color::Red, format!("USB link closed: {e}"));
                }
            }
        }
        for n in app.nodes.iter_mut() {
            n.tick();
        }
        if last_draw.elapsed() > Duration::from_millis(40) {
            term.draw(|f| draw(f, app))?;
            last_draw = Instant::now();
        }
        if event::poll(Duration::ZERO)? {
            last_draw = Instant::now() - Duration::from_secs(1); // redraw at once after a key
            if let TermEvent::Key(k) = event::read()? {
                if k.kind != KeyEventKind::Press {
                    continue;
                }
                let node = &mut app.nodes[app.cur];
                match k.code {
                    KeyCode::Esc => return Ok(()),
                    KeyCode::Char('c') if k.modifiers.contains(KeyModifiers::CONTROL) => return Ok(()),
                    KeyCode::Tab => app.cur = (app.cur + 1) % app.nodes.len(),
                    KeyCode::Up | KeyCode::Down => {
                        let peers = node.peers();
                        let i = peers.iter().position(|p| *p == node.peer).unwrap_or(0) as i64;
                        let d = if k.code == KeyCode::Up { -1 } else { 1 };
                        node.peer = peers[(i + d).rem_euclid(peers.len() as i64) as usize].clone();
                    }
                    KeyCode::Enter => {
                        let t = std::mem::take(&mut app.input);
                        let t = t.trim();
                        if t.starts_with('/') {
                            node.command(t);
                        } else if !t.is_empty() {
                            node.send_text(t);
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
}

/// Espressif USB-Serial-JTAG ports (303a:1001, on the S3 and the C6), as (path, default name).
/// Linux: read from sysfs, so no libudev is needed; elsewhere, whatever serialport lists as USB 303a:1001.
fn detect() -> Vec<(String, String)> {
    let mut found = Vec::new();
    if let Ok(rd) = std::fs::read_dir("/sys/class/tty") {
        for e in rd.flatten() {
            let tty = e.file_name().to_string_lossy().to_string();
            if !tty.starts_with("ttyACM") {
                continue;
            }
            // .../ttyACMn/device is the USB interface; its parent is the USB device
            let dev = e.path().join("device/..");
            let rd = |f: &str| std::fs::read_to_string(dev.join(f)).map(|v| v.trim().to_lowercase()).unwrap_or_default();
            if rd("idVendor") == "303a" && rd("idProduct") == "1001" {
                let serial = rd("serial").replace(':', "");
                let tail = serial.get(serial.len().saturating_sub(4)..).unwrap_or("").to_uppercase();
                found.push((format!("/dev/{tty}"), format!("PC-{tail}")));
            }
        }
    }
    if found.is_empty() {
        for p in serialport::available_ports().unwrap_or_default() {
            if let serialport::SerialPortType::UsbPort(u) = &p.port_type {
                if u.vid == 0x303a && u.pid == 0x1001 {
                    let s = u.serial_number.clone().unwrap_or_default().replace(':', "");
                    let tail = s.get(s.len().saturating_sub(4)..).unwrap_or("").to_uppercase();
                    found.push((p.port_name.clone(), format!("PC-{tail}")));
                }
            }
        }
    }
    found.sort();
    found
}

fn main() -> Result<()> {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    if args.first().is_some_and(|a| a == "-h" || a == "--help") {
        bail!("usage: opal-tui [PORT[=NAME]...]   with no PORT, every ESP32-S3/C6 on USB is used");
    }
    if args.is_empty() {
        let found = detect();
        if found.is_empty() {
            bail!("no ESP32-S3/C6 found on USB (Espressif USB-Serial-JTAG, 303a:1001); plug one in or give PORT");
        }
        for (p, n) in &found {
            eprintln!("found {p} ({n})");
        }
        args = found.into_iter().map(|(p, n)| format!("{p}={n}")).collect();
    }
    let (tx, rx) = mpsc::channel();
    let mut nodes = Vec::new();
    for (i, a) in args.iter().enumerate() {
        let (path, name) = a.split_once('=').map(|(p, n)| (p.to_string(), n.to_string())).unwrap_or((a.clone(), format!("PC node {}", i + 1)));
        let mut n = Node::new(path.clone(), name);
        n.link = Some(Link::open(i, &path, tx.clone())?);
        let p = n.path.clone();
        n.log(Color::DarkGray, format!("opened {p}; waiting for the board to boot"));
        nodes.push(n);
    }
    let mut app = App { nodes, cur: 0, input: String::new(), rx };
    let mut term = ratatui::init();
    let r = run(&mut term, &mut app);
    ratatui::restore();
    r
}
