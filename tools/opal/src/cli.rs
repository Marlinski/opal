//! `opal <command>`: the command line side. Every command talks to the dongles through opald's control
//! sockets (/run/opal/*.sock), the same binary HCI the TUI uses; nothing here touches a USB port.

use std::collections::BTreeMap;
use std::net::{Ipv4Addr, Ipv6Addr};
use std::sync::mpsc::Receiver;
use std::time::{Duration, Instant};

use anyhow::{Context, Result, anyhow, bail};
use opal_hci::{
    Addr, Controller, Event, Info, Link, NBR_AWAY, NBR_BACK, NBR_LOST, NBR_NEW, NBR_PRESENT, NBR_UPDATED, Nbr, Setting, Up,
    addr_parse, addr_str, ipv4_of, ipv6_ll_of, ipv6_of, op, status_str, svc_id,
};
use serde_json::{Value, json};

pub const HELP: &str = "\
opal: OPAL on this computer

usage:
  opal                                   open the messenger TUI on every dongle (same as `opal tui`)
  opal tui [--name NAME] [SOCKET...]     the TUI on chosen dongles

  opal get devices                       the OPAL dongles on this computer (alias: local, dongles)
  opal get nodes                         every node heard, across all dongles (alias: nbrs, neighbours)
  opal get services                      every service advertised by the nodes (alias: svc)
  opal get settings                      runtime settings of each dongle
  opal get stats                         frame counters of each dongle
  opal get node NODE                     everything about one node (same as `opal describe NODE`)
  opal get links [--ratio] [--passive [S]]  node × node matrix of signal (or % of beacons received):
                                         asks each node in range, or only listens S seconds for the
                                         periodic reports sent in our meshes
  opal get links NODE                    one row of it: NODE's own links, as NODE hears them
  opal get meshes                        the meshes each dongle belongs to, and members in range
  opal describe NODE                     ... a node: addresses, key, services, signal, which dongle hears it
  opal describe device DEV               ... a dongle: chip, firmware, addresses, settings, counters

  opal ip NODE [-4|--ll]                 a node's address, for scripts: ssh user@$(opal ip phone)
  opal ping NODE [ping options]          ping a node through the dongle that hears it best
  opal watch                             stream neighbour, service and channel events (Ctrl-C to stop)

  opal set SETTING VALUE|default         change a runtime setting (kept in the dongle's flash)
  opal name NAME                         advertise a display name (service opal.name)
  opal status TEXT                       advertise a status (service opal.status)
  opal advertise SERVICE [DATA]          advertise any service in the beacons
  opal withdraw SERVICE                  stop advertising it
  opal mesh new                          create a mesh (a random key) and join it; prints the key to share
  opal mesh join KEY|PASSPHRASE          join a mesh (32 hex digits, or any passphrase)
  opal mesh leave SLOT|ID                leave it
  opal radio on|off                      silent and deaf, as if out of range (testing)
  opal privacy on|off [EPOCH_S]          rotating identities: key, link address and IP addresses
  opal update FIRMWARE.bin               update the dongle's firmware (rolls back if the new one fails)
  opal reboot                            restart the dongle

NODE is a name it advertises (opal.name or opal.host), its OPAL address (or the first bytes of it),
or one of its IP addresses. DEV is an interface (opal-2abc), its last part (2abc) or a socket path.

options:
  -d, --device DEV      only this dongle (commands that change a dongle need it when several are plugged in)
  -o, --output FORMAT   table (default), wide (all columns) or json
  -h, --help            this help
";

// ------------------------------------------------------------------ well-known services

const KNOWN: &[&str] = &["opal.name", "opal.status", "opal.host", "opal.chat"];

fn svc_name(id: u32) -> String {
    KNOWN.iter().find(|n| svc_id(n) == id).map(|n| n.to_string()).unwrap_or_else(|| format!("0x{id:08x}"))
}

fn svc_parse(s: &str) -> u32 {
    if let Some(h) = s.strip_prefix("0x") {
        if let Ok(v) = u32::from_str_radix(h, 16) {
            return v;
        }
    }
    svc_id(s)
}

fn data_str(d: &[u8]) -> String {
    match std::str::from_utf8(d) {
        Ok(s) if s.chars().all(|c| !c.is_control()) => s.to_string(),
        _ => d.iter().map(|b| format!("{b:02x}")).collect(),
    }
}

/// The name a node advertises: opal.name, else opal.host.
fn name_of(services: &[(u32, Vec<u8>)]) -> Option<String> {
    ["opal.name", "opal.host"].iter().find_map(|n| services.iter().find(|(i, _)| *i == svc_id(n)).map(|(_, d)| data_str(d)))
}

/// A setting's value as people read it.
fn value_str(s: &Setting) -> String {
    // phy_rate: 0 automatic, else 1 + an index in the firmware's rate table
    const RATES: [&str; 27] = [
        "automatic", "1 Mb/s DSSS", "2 Mb/s DSSS", "6 Mb/s", "9 Mb/s", "12 Mb/s", "18 Mb/s", "24 Mb/s", "36 Mb/s",
        "48 Mb/s", "54 Mb/s", "MCS0", "MCS1", "MCS2", "MCS3", "MCS4", "MCS5", "MCS6", "MCS7", "MCS0 SGI", "MCS1 SGI",
        "MCS2 SGI", "MCS3 SGI", "MCS4 SGI", "MCS5 SGI", "MCS6 SGI", "MCS7 SGI",
    ];
    match s.name.as_str() {
        "phy_rate" => RATES.get(s.value as usize).map(|r| r.to_string()).unwrap_or_else(|| s.value.to_string()),
        _ => s.value.to_string(),
    }
}

/// A beacon reception ratio; 0 means unknown (the node's firmware sends no beacon counter).
fn pct(r: u8) -> String {
    if r == 0 { "?".into() } else { format!("{r}%") }
}

/// Mesh slots from a bitmask (bit k-1 = slot k).
fn slots(bits: u8) -> Vec<u8> {
    (1..=8).filter(|k| bits & (1 << (k - 1)) != 0).collect()
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

// ------------------------------------------------------------------ talking to the dongles

/// One dongle, reached through its opald.
struct Dev {
    sock: String,
    ifname: String,
    ctl: Controller,
    rx: Receiver<Up>,
    info: Info,
}

/// A neighbour as one dongle hears it.
#[derive(Clone)]
struct Heard {
    nbr: Nbr,
    services: Vec<(u32, Vec<u8>)>,
}

impl Dev {
    fn open(sock: &str) -> Result<Dev> {
        let (ctl, rx) = Controller::open(sock).with_context(|| format!("{sock}: is opald running?"))?;
        let info = ctl.info().with_context(|| format!("{sock}: no answer"))?;
        let ifname = std::path::Path::new(sock).file_stem().map(|s| s.to_string_lossy().to_string()).unwrap_or_default();
        Ok(Dev { sock: sock.to_string(), ifname, ctl, rx, info })
    }

    /// The neighbour table with each neighbour's services. opald answers from what it already knows, so
    /// this takes a few milliseconds.
    fn neighbours(&self) -> Result<BTreeMap<Addr, Heard>> {
        let mut m: BTreeMap<Addr, Heard> = BTreeMap::new();
        self.ctl.ok(op::SVC_SUBSCRIBE, &u32::MAX.to_be_bytes())?;
        let r = self.ctl.ok(op::NBR_LIST, &[])?;
        let count = r.first().copied().unwrap_or(0) as usize;
        let mut svcs: BTreeMap<Addr, Vec<(u32, Vec<u8>)>> = BTreeMap::new();
        // events that answer the two requests come before or just after their responses
        let end = Instant::now() + Duration::from_millis(250);
        loop {
            let left = end.saturating_duration_since(Instant::now());
            match self.rx.recv_timeout(left.max(Duration::from_millis(1))) {
                Ok(Up::Event(Event::Nbr(n), _)) if n.event == NBR_PRESENT => {
                    m.insert(n.addr, Heard { nbr: n, services: Vec::new() });
                }
                Ok(Up::Event(Event::Svc { addr, services }, _)) => {
                    svcs.insert(addr, services);
                }
                Ok(_) => {}
                Err(_) => break,
            }
            if Instant::now() >= end || (m.len() >= count && Instant::now() + Duration::from_millis(200) >= end) {
                break;
            }
        }
        for (a, s) in svcs {
            if let Some(h) = m.get_mut(&a) {
                h.services = s;
            }
        }
        Ok(m)
    }

    /// Our own table, in the form a neighbour's report takes.
    fn own_links(&self) -> Result<Vec<Link>> {
        Ok(self.neighbours()?.values().map(|h| Link { addr: h.nbr.addr, rssi: h.nbr.rssi, ratio: h.nbr.ratio, age_ms: h.nbr.age_ms }).collect())
    }

    fn meshes(&self) -> Result<Vec<(u8, [u8; 4], u8)>> {
        let r = self.ok(op::MESH_LIST, &[], "meshes")?;
        let n = r.first().copied().unwrap_or(0) as usize;
        Ok((0..n).filter(|i| r.len() >= 1 + (i + 1) * 6).map(|i| {
            let e = &r[1 + i * 6..];
            (e[0], [e[1], e[2], e[3], e[4]], e[5])
        }).collect())
    }

    fn stats(&self) -> Result<Vec<(&'static str, u32)>> {
        let r = self.ctl.ok(op::STATS, &[])?;
        const NAMES: [&str; 15] = [
            "tx_beacon", "tx_data", "tx_group", "tx_fail", "tx_bytes", "rx_beacon", "rx_data", "rx_group", "rx_bad",
            "rx_auth_fail", "rx_replay", "rx_unknown", "rx_foreign", "suppressed", "rotations",
        ];
        Ok(NAMES.iter().enumerate().filter(|(i, _)| r.len() >= i * 4 + 4).map(|(i, n)| (*n, u32::from_le_bytes(r[i * 4..i * 4 + 4].try_into().unwrap()))).collect())
    }

    fn ok(&self, opc: u8, params: &[u8], what: &str) -> Result<Vec<u8>> {
        match self.ctl.cmd(opc, params, Duration::from_secs(5)) {
            Ok((0, r)) => Ok(r),
            Ok((st, _)) => bail!("{}: {what}: {}", self.ifname, status_str(st)),
            Err(e) => bail!("{}: {what}: {e}", self.ifname),
        }
    }
}

fn sockets() -> Vec<String> {
    crate::sockets()
}

fn matches_dev(sock: &str, want: &str) -> bool {
    let stem = std::path::Path::new(sock).file_stem().map(|s| s.to_string_lossy().to_string()).unwrap_or_default();
    sock == want || stem == want || stem.trim_start_matches("opal-") == want.trim_start_matches("opal-")
}

fn open_devs(want: Option<&str>) -> Result<Vec<Dev>> {
    let all = sockets();
    if all.is_empty() {
        bail!("no opald running (/run/opal/*.sock): plug a dongle in, or install opald with `sudo dist/install.sh`");
    }
    let chosen: Vec<String> = match want {
        Some(w) if w.ends_with(".sock") => vec![w.to_string()],
        Some(w) => all.into_iter().filter(|s| matches_dev(s, w)).collect(),
        None => all,
    };
    if chosen.is_empty() {
        bail!("no dongle matches '{}' (see `opal get devices`)", want.unwrap_or_default());
    }
    let mut v = Vec::new();
    for s in &chosen {
        match Dev::open(s) {
            Ok(d) => v.push(d),
            Err(e) if chosen.len() > 1 => eprintln!("warning: {e:#}"),
            Err(e) => return Err(e),
        }
    }
    Ok(v)
}

/// For commands that change a dongle: exactly one, either chosen or the only one plugged in.
fn one_dev(want: Option<&str>) -> Result<Dev> {
    let mut v = open_devs(want)?;
    if v.len() > 1 {
        let names: Vec<&str> = v.iter().map(|d| d.ifname.as_str()).collect();
        bail!("several dongles ({}): choose one with -d", names.join(", "));
    }
    Ok(v.remove(0))
}

// ------------------------------------------------------------------ the mesh as seen from here

/// How one of our dongles hears a node.
struct Via {
    dev: String,
    rssi: i8,
    ratio: u8,
    age_ms: u32,
    away_ch: u8,
    away_ms: u32,
    contact: String,
    meshes: u8, // meshes of that dongle the node proved membership of (bit k-1 = slot k)
}

/// A node of the mesh, merged over every dongle that hears it.
struct Node {
    addr: Addr,
    pub_key: [u8; 32],
    services: Vec<(u32, Vec<u8>)>,
    /// the dongles that hear it, best signal first
    via: Vec<Via>,
    /// one of our own dongles, heard by another
    local: Option<String>,
}

impl Node {
    fn svc(&self, name: &str) -> Option<String> {
        let id = svc_id(name);
        self.services.iter().find(|(i, _)| *i == id).map(|(_, d)| data_str(d))
    }
    fn name(&self) -> String {
        self.svc("opal.name").or_else(|| self.svc("opal.host")).unwrap_or_default()
    }
    fn label(&self) -> String {
        let n = self.name();
        if n.is_empty() { format!("opal-{}", addr_str(&self.addr).replace(':', "")) } else { n }
    }
}

fn mesh(devs: &[Dev]) -> Result<Vec<Node>> {
    let mut nodes: BTreeMap<Addr, Node> = BTreeMap::new();
    for d in devs {
        for (a, h) in d.neighbours()? {
            let n = nodes.entry(a).or_insert_with(|| Node {
                addr: a,
                pub_key: h.nbr.pub_key,
                services: Vec::new(),
                via: Vec::new(),
                local: None,
            });
            if n.services.is_empty() {
                n.services = h.services.clone();
            }
            let away = if h.nbr.away_ch != 0 { (h.nbr.away_ch, h.nbr.away_ms) } else { (0, 0) };
            n.via.push(Via {
                dev: d.ifname.clone(),
                rssi: h.nbr.rssi,
                ratio: h.nbr.ratio,
                age_ms: h.nbr.age_ms,
                away_ch: away.0,
                away_ms: away.1,
                contact: h.nbr.contact_name.clone(),
                meshes: h.nbr.meshes,
            });
        }
    }
    for d in devs {
        if let Some(n) = nodes.get_mut(&d.info.addr) {
            n.local = Some(d.ifname.clone());
        }
    }
    let mut v: Vec<Node> = nodes.into_values().collect();
    for n in &mut v {
        n.via.sort_by(|a, b| b.rssi.cmp(&a.rssi));
    }
    v.sort_by(|a, b| a.local.is_some().cmp(&b.local.is_some()).then(b.via[0].rssi.cmp(&a.via[0].rssi)));
    Ok(v)
}

fn find<'a>(nodes: &'a [Node], q: &str) -> Result<&'a Node> {
    let ql = q.to_lowercase();
    let flat = ql.replace([':', '-'], "");
    let by = |f: &dyn Fn(&Node) -> bool| nodes.iter().filter(|n| f(n)).collect::<Vec<_>>();
    let tries: Vec<Vec<&Node>> = vec![
        by(&|n| n.name().to_lowercase() == ql || n.label().to_lowercase() == ql),
        by(&|n| addr_parse(q) == Some(n.addr)),
        by(&|n| q.parse::<Ipv6Addr>().is_ok_and(|ip| ip == ipv6_of(&n.pub_key) || ip == ipv6_ll_of(&n.pub_key))),
        by(&|n| q.parse::<Ipv4Addr>().is_ok_and(|ip| ip == ipv4_of(&n.pub_key))),
        by(&|n| flat.len() >= 2 && flat.chars().all(|c| c.is_ascii_hexdigit()) && (hex(&n.addr).starts_with(&flat) || (flat.len() >= 4 && hex(&n.addr).ends_with(&flat)))),
        by(&|n| n.name().to_lowercase().starts_with(&ql)),
    ];
    for t in tries {
        match t.len() {
            0 => continue,
            1 => return Ok(t[0]),
            _ => bail!("'{q}' matches several nodes: {}", t.iter().map(|n| n.label()).collect::<Vec<_>>().join(", ")),
        }
    }
    bail!("no node '{q}' (see `opal get nodes`)")
}

// ------------------------------------------------------------------ output

#[derive(PartialEq, Clone, Copy)]
enum Out {
    Table,
    Wide,
    Json,
}

fn table(head: &[&str], rows: Vec<Vec<String>>) {
    let mut w: Vec<usize> = head.iter().map(|h| h.len()).collect();
    for r in &rows {
        for (i, c) in r.iter().enumerate() {
            w[i] = w[i].max(c.chars().count());
        }
    }
    let line = |cells: Vec<String>| {
        let s: Vec<String> = cells.iter().enumerate().map(|(i, c)| format!("{c:<width$}", width = w[i])).collect();
        println!("{}", s.join("  ").trim_end());
    };
    line(head.iter().map(|h| h.to_string()).collect());
    for r in rows {
        line(r);
    }
}

fn ago(ms: u32) -> String {
    if ms < 1000 { format!("{ms}ms") } else if ms < 120_000 { format!("{}s", ms / 1000) } else { format!("{}m", ms / 60_000) }
}

fn node_json(n: &Node) -> Value {
    json!({
        "name": n.name(),
        "addr": addr_str(&n.addr),
        "ipv6": ipv6_of(&n.pub_key).to_string(),
        "ipv6_ll": ipv6_ll_of(&n.pub_key).to_string(),
        "ipv4": ipv4_of(&n.pub_key).to_string(),
        "pub": hex(&n.pub_key),
        "local": n.local,
        "services": n.services.iter().map(|(id, d)| json!({"name": svc_name(*id), "id": format!("0x{id:08x}"), "data": data_str(d)})).collect::<Vec<_>>(),
        "via": n.via.iter().map(|v| json!({"device": v.dev, "rssi": v.rssi, "ratio": v.ratio, "age_ms": v.age_ms, "away_channel": v.away_ch, "away_ms": v.away_ms, "contact": v.contact, "mesh_slots": slots(v.meshes)})).collect::<Vec<_>>(),
    })
}

fn dev_json(d: &Dev, nbrs: usize) -> Value {
    let i = &d.info;
    json!({
        "device": d.ifname, "socket": d.sock, "chip": i.chip, "rev": i.rev, "firmware": i.firmware,
        "addr": addr_str(&i.addr), "ipv6": ipv6_of(&i.pub_key).to_string(), "ipv6_ll": ipv6_ll_of(&i.pub_key).to_string(),
        "ipv4": ipv4_of(&i.pub_key).to_string(), "pub": hex(&i.pub_key), "channel": i.channel, "privacy": i.privacy,
        "epoch": i.epoch, "partition": i.partition, "ota": i.ota, "pending_verify": i.pending_verify, "api": i.api,
        "neighbours": nbrs,
    })
}

fn setting_json(s: &Setting) -> Value {
    json!({"name": s.name, "value": s.value, "min": s.min, "max": s.max, "default": s.default, "after_reboot": s.after_reboot})
}

// ------------------------------------------------------------------ commands

pub fn run(args: Vec<String>) -> Result<()> {
    let mut dev: Option<String> = None;
    let mut out = Out::Table;
    let mut rest: Vec<String> = Vec::new();
    let mut it = args.into_iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "-d" | "--device" => dev = Some(it.next().ok_or_else(|| anyhow!("-d needs a device"))?),
            "-o" | "--output" => {
                out = match it.next().as_deref() {
                    Some("json") => Out::Json,
                    Some("wide") => Out::Wide,
                    Some("table") => Out::Table,
                    o => bail!("-o: table, wide or json (not {o:?})"),
                }
            }
            "-h" | "--help" | "help" => {
                print!("{HELP}");
                return Ok(());
            }
            // everything after the node of `opal ping` goes to ping, as given
            _ if rest.first().is_some_and(|c| c == "ping") && rest.len() >= 2 => {
                rest.push(a);
                rest.extend(it.by_ref());
            }
            _ => rest.push(a),
        }
    }
    let d = dev.as_deref();
    let r: Vec<&str> = rest.iter().map(|s| s.as_str()).collect();
    match r.as_slice() {
        ["get", "devices" | "device" | "dev" | "local" | "dongles" | "dongle"] => get_devices(d, out),
        ["get", "nodes" | "node" | "nbrs" | "neighbours" | "neighbors"] => get_nodes(d, out),
        ["get", "links" | "link" | "nbrs", q] if !q.starts_with('-') => get_nbrs_of(d, q, out),
        ["get", "links" | "matrix", opts @ ..] => get_links(d, opts, out),
        ["get", "meshes" | "mesh"] => get_meshes(d, out),
        ["mesh", "join", secret @ ..] if !secret.is_empty() => mesh_join(d, &secret.join(" ")),
        ["mesh", "new"] => mesh_new(d),
        ["mesh", "leave", which] => mesh_leave(d, which),
        ["get", "node" | "nodes", q] | ["describe" | "desc", "node", q] => describe_node(d, q, out),
        ["describe" | "desc", "device" | "dev" | "dongle", q] => describe_device(q, out),
        ["describe" | "desc", "device" | "dev" | "dongle"] => describe_device(d.unwrap_or(""), out),
        ["describe" | "desc", q] => describe_node(d, q, out),
        ["get", "services" | "service" | "svc"] => get_services(d, out),
        ["get", "settings" | "setting" | "config"] => get_settings(d, out),
        ["get", "stats" | "stat" | "counters"] => get_stats(d, out),
        ["ip", q, opts @ ..] => ip(d, q, opts),
        ["ping", q, opts @ ..] => ping(d, q, opts),
        ["watch"] => watch(d),
        ["set", name, value] => set(d, name, value, out),
        ["name", v @ ..] if !v.is_empty() => advertise(d, "opal.name", Some(&v.join(" "))),
        ["status", v @ ..] if !v.is_empty() => advertise(d, "opal.status", Some(&v.join(" "))),
        ["advertise", s, v @ ..] => advertise(d, s, if v.is_empty() { None } else { Some(v.join(" ")) }.as_deref()),
        ["withdraw", s] => withdraw(d, s),
        ["radio", v @ ("on" | "off")] => {
            let x = one_dev(d)?;
            x.ok(op::RADIO, &[(*v == "on") as u8], "radio")?;
            println!("{}: radio {v}", x.ifname);
            Ok(())
        }
        ["privacy", v @ ("on" | "off"), e @ ..] => {
            let x = one_dev(d)?;
            let epoch: u32 = e.first().map(|s| s.parse()).transpose().context("epoch in seconds")?.unwrap_or(0);
            let mut p = vec![(*v == "on") as u8];
            p.extend_from_slice(&epoch.to_le_bytes());
            x.ok(op::PRIV_SET, &p, "privacy")?;
            println!("{}: privacy {v}{}", x.ifname, if *v == "on" { ": key, link address and IP addresses now rotate" } else { "" });
            Ok(())
        }
        ["update", path] => update(d, path),
        ["reboot"] => {
            let x = one_dev(d)?;
            let _ = x.ctl.cmd(op::REBOOT, &[], Duration::from_secs(2));
            println!("{}: restarting", x.ifname);
            Ok(())
        }
        [] => bail!("no command\n\n{HELP}"),
        _ => bail!("unknown command: opal {}\n(opal --help lists them)", r.join(" ")),
    }
}

fn get_devices(d: Option<&str>, out: Out) -> Result<()> {
    let devs = open_devs(d)?;
    let counts: Vec<usize> = devs.iter().map(|x| x.neighbours().map(|m| m.len()).unwrap_or(0)).collect();
    if out == Out::Json {
        println!("{}", serde_json::to_string_pretty(&devs.iter().zip(&counts).map(|(x, c)| dev_json(x, *c)).collect::<Vec<_>>())?);
        return Ok(());
    }
    let wide = out == Out::Wide;
    let mut head = vec!["DEVICE", "CHIP", "FIRMWARE", "ADDR", "IPV6", "IPV4", "CH", "PRIVACY", "NODES"];
    if wide {
        head.extend(["PARTITION", "SOCKET"]);
    }
    let rows = devs
        .iter()
        .zip(&counts)
        .map(|(x, c)| {
            let i = &x.info;
            let mut r = vec![
                x.ifname.clone(),
                format!("{} r{}", i.chip, i.rev),
                i.firmware.clone(),
                addr_str(&i.addr),
                ipv6_of(&i.pub_key).to_string(),
                ipv4_of(&i.pub_key).to_string(),
                i.channel.to_string(),
                if i.privacy { "on".into() } else { "off".into() },
                c.to_string(),
            ];
            if wide {
                r.extend([format!("{}{}", i.partition, if i.pending_verify { " (pending)" } else { "" }), x.sock.clone()]);
            }
            r
        })
        .collect();
    table(&head, rows);
    Ok(())
}

fn get_nodes(d: Option<&str>, out: Out) -> Result<()> {
    let devs = open_devs(d)?;
    let nodes = mesh(&devs)?;
    if out == Out::Json {
        println!("{}", serde_json::to_string_pretty(&nodes.iter().map(node_json).collect::<Vec<_>>())?);
        return Ok(());
    }
    if nodes.is_empty() {
        println!("no node heard (dongles: {})", devs.iter().map(|x| x.ifname.as_str()).collect::<Vec<_>>().join(", "));
        return Ok(());
    }
    let wide = out == Out::Wide;
    let mut head = vec!["NAME", "ADDR", "IPV6", "IPV4", "SIGNAL", "RX", "SEEN", "VIA", "SERVICES"];
    if wide {
        head.extend(["MESHES", "STATUS", "LINK-LOCAL", "KEY"]);
    }
    let rows = nodes
        .iter()
        .map(|n| {
            let v = &n.via[0];
            let mut via = v.dev.clone();
            if n.via.len() > 1 {
                via += &format!(" +{}", n.via.len() - 1);
            }
            let mut name = n.label();
            if let Some(l) = &n.local {
                name += &format!(" (this pc: {l})");
            }
            let mut seen = ago(v.age_ms);
            if v.away_ch != 0 {
                seen += &format!(", away ch {}", v.away_ch);
            }
            let mut r = vec![
                name,
                addr_str(&n.addr),
                ipv6_of(&n.pub_key).to_string(),
                ipv4_of(&n.pub_key).to_string(),
                format!("{} dBm", v.rssi),
                pct(v.ratio),
                seen,
                via,
                n.services.iter().map(|(id, _)| svc_name(*id)).collect::<Vec<_>>().join(","),
            ];
            if wide {
                let m: Vec<String> = n.via.iter().filter(|v| v.meshes != 0).map(|v| format!("{}:{:?}", v.dev, slots(v.meshes))).collect();
                r.extend([m.join(" "), n.svc("opal.status").unwrap_or_default(), ipv6_ll_of(&n.pub_key).to_string(), hex(&n.pub_key[..8]) + "…"]);
            }
            r
        })
        .collect();
    table(&head, rows);
    Ok(())
}

fn get_services(d: Option<&str>, out: Out) -> Result<()> {
    let devs = open_devs(d)?;
    let nodes = mesh(&devs)?;
    let mut rows = Vec::new();
    let mut js = Vec::new();
    for n in &nodes {
        for (id, data) in &n.services {
            rows.push(vec![n.label(), svc_name(*id), format!("0x{id:08x}"), data_str(data)]);
            js.push(json!({"node": n.label(), "addr": addr_str(&n.addr), "service": svc_name(*id), "id": format!("0x{id:08x}"), "data": data_str(data)}));
        }
    }
    if out == Out::Json {
        println!("{}", serde_json::to_string_pretty(&js)?);
    } else if rows.is_empty() {
        println!("no service advertised");
    } else {
        table(&["NODE", "SERVICE", "ID", "DATA"], rows);
    }
    Ok(())
}

fn get_settings(d: Option<&str>, out: Out) -> Result<()> {
    let devs = open_devs(d)?;
    let all: Vec<(String, Vec<Setting>)> = devs.iter().map(|x| Ok((x.ifname.clone(), x.ctl.settings()?))).collect::<Result<_>>()?;
    if out == Out::Json {
        let v: serde_json::Map<String, Value> = all.iter().map(|(n, s)| (n.clone(), Value::Array(s.iter().map(setting_json).collect()))).collect();
        println!("{}", serde_json::to_string_pretty(&v)?);
        return Ok(());
    }
    let rows = all
        .iter()
        .flat_map(|(n, ss)| {
            ss.iter().map(move |s| {
                vec![
                    n.clone(),
                    s.name.clone(),
                    value_str(s),
                    format!("{}–{}", s.min, s.max),
                    s.default.to_string(),
                    if s.after_reboot { "after reboot".into() } else if s.value != s.default { "changed".into() } else { String::new() },
                ]
            })
        })
        .collect();
    table(&["DEVICE", "SETTING", "VALUE", "RANGE", "DEFAULT", ""], rows);
    Ok(())
}

fn get_stats(d: Option<&str>, out: Out) -> Result<()> {
    let devs = open_devs(d)?;
    let all: Vec<(String, Vec<(&str, u32)>)> = devs.iter().map(|x| Ok((x.ifname.clone(), x.stats()?))).collect::<Result<_>>()?;
    if out == Out::Json {
        let v: serde_json::Map<String, Value> =
            all.iter().map(|(n, s)| (n.clone(), Value::Object(s.iter().map(|(k, v)| (k.to_string(), json!(v))).collect()))).collect();
        println!("{}", serde_json::to_string_pretty(&v)?);
        return Ok(());
    }
    let mut head = vec!["COUNTER"];
    head.extend(all.iter().map(|(n, _)| n.as_str()));
    let rows = (0..all.first().map(|a| a.1.len()).unwrap_or(0))
        .map(|i| {
            let mut r = vec![all[0].1[i].0.to_string()];
            r.extend(all.iter().map(|(_, s)| s.get(i).map(|x| x.1.to_string()).unwrap_or_default()));
            r
        })
        .collect();
    table(&head, rows);
    Ok(())
}

fn describe_node(d: Option<&str>, q: &str, out: Out) -> Result<()> {
    let devs = open_devs(d)?;
    let nodes = mesh(&devs)?;
    // one of our own dongles, asked by name: describe it as a device
    if let Some(x) = devs.iter().find(|x| matches_dev(&x.sock, q)) {
        if find(&nodes, q).is_err() {
            return describe_device(&x.ifname, out);
        }
    }
    let n = find(&nodes, q)?;
    if out == Out::Json {
        println!("{}", serde_json::to_string_pretty(&node_json(n))?);
        return Ok(());
    }
    let kv = |k: &str, v: String| println!("{k:<12}{v}");
    kv("Name:", n.label());
    if let Some(l) = &n.local {
        kv("", format!("one of this computer's dongles ({l})"));
    }
    if let Some(s) = n.svc("opal.status") {
        kv("Status:", s);
    }
    kv("Address:", addr_str(&n.addr));
    kv("IPv6:", ipv6_of(&n.pub_key).to_string());
    kv("Link-local:", ipv6_ll_of(&n.pub_key).to_string());
    kv("IPv4:", ipv4_of(&n.pub_key).to_string());
    kv("Key:", hex(&n.pub_key));
    println!("Heard by:");
    for v in &n.via {
        let mut s = format!("  {:<12}{:>4} dBm, {}% of its beacons received, {} ago", v.dev, v.rssi, v.ratio, ago(v.age_ms));
        if v.away_ch != 0 {
            s += &format!(", away on channel {} for {}", v.away_ch, ago(v.away_ms));
        }
        if !v.contact.is_empty() {
            s += &format!(", recognised contact '{}'", v.contact);
        }
        if v.meshes != 0 {
            s += &format!(", member of mesh slot {:?}", slots(v.meshes));
        }
        println!("{s}");
    }
    println!("Services:");
    if n.services.is_empty() {
        println!("  none");
    }
    for (id, data) in &n.services {
        println!("  {:<14}0x{id:08x}  {}", svc_name(*id), data_str(data));
    }
    Ok(())
}

fn describe_device(q: &str, out: Out) -> Result<()> {
    let x = one_dev(if q.is_empty() { None } else { Some(q) })?;
    let nbrs = x.neighbours()?;
    let settings = x.ctl.settings()?;
    let stats = x.stats()?;
    if out == Out::Json {
        let mut v = dev_json(&x, nbrs.len());
        v["settings"] = Value::Array(settings.iter().map(setting_json).collect());
        v["stats"] = Value::Object(stats.iter().map(|(k, n)| (k.to_string(), json!(n))).collect());
        println!("{}", serde_json::to_string_pretty(&v)?);
        return Ok(());
    }
    let i = &x.info;
    let kv = |k: &str, v: String| println!("{k:<12}{v}");
    kv("Device:", format!("{} ({})", x.ifname, x.sock));
    kv("Chip:", format!("{} rev {}, HCI api {}", i.chip, i.rev, i.api));
    kv("Firmware:", format!("{} in {}{}", i.firmware, i.partition, if i.pending_verify { ", pending verification" } else { "" }));
    kv("Address:", addr_str(&i.addr));
    kv("IPv6:", ipv6_of(&i.pub_key).to_string());
    kv("Link-local:", ipv6_ll_of(&i.pub_key).to_string());
    kv("IPv4:", ipv4_of(&i.pub_key).to_string());
    kv("Key:", hex(&i.pub_key));
    kv("Channel:", i.channel.to_string());
    kv("Privacy:", if i.privacy { format!("on, epoch {}", i.epoch) } else { "off".into() });
    kv("Neighbours:", nbrs.len().to_string());
    println!("Settings:");
    for s in &settings {
        let rate = if s.name == "phy_rate" { " (0 = automatic, 3 = 6 Mb/s, 7 = 24 Mb/s, 11..18 = MCS0..7, 19..26 = MCS0..7 SGI)" } else { "" };
        println!("  {:<18}{:>8}   ({}–{}, default {}{}){rate}", s.name, value_str(s), s.min, s.max, s.default, if s.after_reboot { ", after reboot" } else { "" });
    }
    println!("Counters:");
    for c in stats.chunks(5) {
        println!("  {}", c.iter().map(|(k, v)| format!("{k} {v}")).collect::<Vec<_>>().join(" · "));
    }
    Ok(())
}

fn ip(d: Option<&str>, q: &str, opts: &[&str]) -> Result<()> {
    let devs = open_devs(d)?;
    let nodes = mesh(&devs)?;
    let k = match find(&nodes, q) {
        Ok(n) => n.pub_key,
        Err(e) => match devs.iter().find(|x| matches_dev(&x.sock, q)) {
            Some(x) => x.info.pub_key,
            None => return Err(e),
        },
    };
    match opts {
        ["-4"] => println!("{}", ipv4_of(&k)),
        ["--ll"] => println!("{}", ipv6_ll_of(&k)),
        [] => println!("{}", ipv6_of(&k)),
        _ => bail!("opal ip NODE [-4|--ll]"),
    }
    Ok(())
}

fn ping(d: Option<&str>, q: &str, opts: &[&str]) -> Result<()> {
    let devs = open_devs(d)?;
    let nodes = mesh(&devs)?;
    let n = find(&nodes, q)?;
    if let Some(l) = &n.local {
        eprintln!("note: {} is this computer's own dongle {l}; the kernel answers locally, nothing goes over the air", n.label());
    }
    let (ifname, rssi) = (&n.via[0].dev, n.via[0].rssi);
    let v4 = opts.contains(&"-4");
    let addr = if v4 { ipv4_of(&n.pub_key).to_string() } else { ipv6_of(&n.pub_key).to_string() };
    let extra: Vec<&str> = opts.iter().copied().filter(|o| *o != "-4").collect();
    eprintln!("ping {} ({addr}) via {ifname}, {rssi} dBm", n.label());
    let st = std::process::Command::new("ping")
        .arg(if v4 { "-4" } else { "-6" })
        .args(["-I", ifname])
        .args(&extra)
        .arg(&addr)
        .status()
        .context("running ping")?;
    std::process::exit(st.code().unwrap_or(1));
}

fn set(d: Option<&str>, name: &str, value: &str, out: Out) -> Result<()> {
    let x = one_dev(d)?;
    let ss = x.ctl.settings()?;
    let s = ss
        .iter()
        .find(|s| s.name == name || s.id.to_string() == name)
        .ok_or_else(|| anyhow!("no setting '{name}'; settings: {}", ss.iter().map(|s| s.name.as_str()).collect::<Vec<_>>().join(", ")))?;
    let v = match value {
        "default" | "reset" => None,
        v => Some(v.parse::<i32>().with_context(|| format!("{name}: a number between {} and {}", s.min, s.max))?),
    };
    let after = x.ctl.set_setting(s.id, v).map_err(|e| anyhow!("{}: {name}: {e}", x.ifname))?;
    let n = after.iter().find(|a| a.id == s.id).unwrap_or(s);
    if out == Out::Json {
        println!("{}", serde_json::to_string_pretty(&setting_json(n))?);
    } else {
        println!("{}: {} = {}{}", x.ifname, n.name, value_str(n), if n.after_reboot { " (applies after a reboot: opal reboot)" } else { "" });
    }
    Ok(())
}

fn advertise(d: Option<&str>, svc: &str, data: Option<&str>) -> Result<()> {
    let x = one_dev(d)?;
    let data = data.unwrap_or("");
    if data.len() > 32 {
        bail!("service data is at most 32 bytes ({} given)", data.len());
    }
    let mut p = svc_parse(svc).to_be_bytes().to_vec();
    p.extend_from_slice(data.as_bytes());
    x.ok(op::SVC_REGISTER, &p, "advertise")?;
    println!("{}: advertising {svc}{} (until the dongle restarts)", x.ifname, if data.is_empty() { String::new() } else { format!(" = {data}") });
    Ok(())
}

fn withdraw(d: Option<&str>, svc: &str) -> Result<()> {
    let x = one_dev(d)?;
    x.ok(op::SVC_WITHDRAW, &svc_parse(svc).to_be_bytes(), "withdraw")?;
    println!("{}: no longer advertising {svc}", x.ifname);
    Ok(())
}

fn watch(d: Option<&str>) -> Result<()> {
    let devs = open_devs(d)?;
    let (tx, rx) = std::sync::mpsc::channel::<(String, Up)>();
    let mut names: BTreeMap<Addr, String> = BTreeMap::new();
    for x in devs {
        for (a, h) in x.neighbours()? {
            names.insert(a, name_of(&h.services).unwrap_or_else(|| format!("opal-{}", addr_str(&a).replace(':', ""))));
        }
        let tx = tx.clone();
        std::thread::spawn(move || {
            let _keep = x.ctl;
            while let Ok(up) = x.rx.recv() {
                let closed = matches!(up, Up::Closed);
                if tx.send((x.ifname.clone(), up)).is_err() || closed {
                    return;
                }
            }
        });
    }
    drop(tx);
    eprintln!("watching {} known node(s); Ctrl-C to stop", names.len());
    let label = |names: &BTreeMap<Addr, String>, a: &Addr| names.get(a).cloned().unwrap_or_else(|| format!("opal-{}", addr_str(a).replace(':', "")));
    while let Ok((dev, up)) = rx.recv() {
        let t = crate::clock();
        match up {
            Up::Closed => println!("{t} {dev}: opald went away"),
            Up::Event(Event::Nbr(n), _) => {
                let what = match n.event {
                    NBR_NEW => format!("new node, {} dBm, {}", n.rssi, ipv6_of(&n.pub_key)),
                    NBR_LOST => "lost".to_string(),
                    NBR_AWAY => format!("away on channel {} for {}", n.away_ch, ago(n.away_ms)),
                    NBR_BACK => "back on the social channel".to_string(),
                    NBR_UPDATED => format!("updated, {} dBm", n.rssi),
                    _ => continue,
                };
                println!("{t} {dev}: {} {what}", label(&names, &n.addr));
            }
            Up::Event(Event::Svc { addr, services }, _) => {
                if let Some(n) = name_of(&services) {
                    names.insert(addr, n);
                }
                let s: Vec<String> = services.iter().map(|(i, d)| format!("{}={}", svc_name(*i), data_str(d))).collect();
                println!("{t} {dev}: {} services: {}", label(&names, &addr), if s.is_empty() { "none".into() } else { s.join(" ") });
            }
            Up::Event(Event::Chan { rendezvous, channel, lease_ms, peer }, _) => {
                if rendezvous {
                    println!("{t} {dev}: rendezvous with {} on channel {channel} for {}", label(&names, &peer), ago(lease_ms));
                } else {
                    println!("{t} {dev}: back on the social channel {channel}");
                }
            }
            Up::Event(Event::Contact { name, from, .. }, _) => println!("{t} {dev}: contact '{name}' shared by {}", label(&names, &from)),
            Up::Event(Event::Links { from, scope, links }, _) => match links {
                Some(l) => {
                    let s: Vec<String> = l.iter().map(|x| format!("{} {} dBm {}", label(&names, &x.addr), x.rssi, pct(x.ratio))).collect();
                    let how = if scope > 0 { format!("periodic report in mesh slot {scope}") } else { "answer".into() };
                    println!("{t} {dev}: {} {how}: {}", label(&names, &from), s.join(", "));
                }
                None => println!("{t} {dev}: {} refused a link query", label(&names, &from)),
            },
            Up::Event(_, _) => {}
        }
    }
    Ok(())
}

// ------------------------------------------------------------------ link tables and meshes

#[derive(Clone)]
enum Answer {
    Table(Vec<Link>),
    Refused,
    Silent,
}

/// Ask nodes for their link tables, each through the dongle that hears it best; wait for the answers.
fn query_links(devs: &[Dev], targets: &[(usize, Addr)], wait: Duration) -> BTreeMap<Addr, Answer> {
    let mut res: BTreeMap<Addr, Answer> = targets.iter().map(|(_, a)| (*a, Answer::Silent)).collect();
    for (di, a) in targets {
        if !matches!(devs[*di].ctl.cmd(op::NBR_QUERY, a, Duration::from_secs(2)), Ok((0, _))) {
            res.insert(*a, Answer::Refused);
        }
    }
    let end = Instant::now() + wait;
    while Instant::now() < end && res.values().any(|v| matches!(v, Answer::Silent)) {
        for d in devs {
            while let Ok(up) = d.rx.recv_timeout(Duration::from_millis(5)) {
                if let Up::Event(Event::Links { from, scope: 0, links }, _) = up {
                    if res.contains_key(&from) {
                        res.insert(from, links.map(Answer::Table).unwrap_or(Answer::Refused));
                    }
                }
            }
        }
    }
    res
}

/// A label for any address: a node's name, one of our dongles, or the address.
fn labeller(devs: &[Dev], nodes: &[Node]) -> impl Fn(&Addr) -> String {
    // names are advertised, so two nodes may share one (opald advertises the host name on every dongle):
    // our own dongles go by interface, other duplicates get the end of their address
    let mut m: BTreeMap<Addr, String> = nodes.iter().map(|n| (n.addr, name_of(&n.services).unwrap_or_else(|| n.label()))).collect();
    for d in devs {
        m.insert(d.info.addr, d.ifname.clone());
    }
    let mut count: BTreeMap<String, usize> = BTreeMap::new();
    for v in m.values() {
        *count.entry(v.clone()).or_default() += 1;
    }
    for (a, v) in m.iter_mut() {
        if count[v.as_str()] > 1 {
            *v = format!("{v}-{:02x}{:02x}", a[4], a[5]);
        }
    }
    move |a: &Addr| m.get(a).cloned().unwrap_or_else(|| addr_str(a))
}

fn get_nbrs_of(d: Option<&str>, q: &str, out: Out) -> Result<()> {
    let devs = open_devs(d)?;
    let nodes = mesh(&devs)?;
    let label = labeller(&devs, &nodes);
    let (who, ans) = if let Some(x) = devs.iter().find(|x| matches_dev(&x.sock, q) || find(&nodes, q).is_ok_and(|n| n.addr == x.info.addr)) {
        (x.info.addr, Answer::Table(x.own_links()?))
    } else {
        let n = find(&nodes, q)?;
        let di = devs.iter().position(|x| x.ifname == n.via[0].dev).unwrap_or(0);
        let r = query_links(&devs, &[(di, n.addr)], Duration::from_millis(1500));
        (n.addr, r.get(&n.addr).cloned().unwrap_or(Answer::Silent))
    };
    let links = match ans {
        Answer::Table(l) => l,
        Answer::Refused => bail!("{} refused: it answers only members of its meshes and its contacts (its nbr_report setting); \
                                  join a mesh with it (opal mesh join ...) or ask it to set nbr_report 2", label(&who)),
        Answer::Silent => bail!("{} did not answer (its firmware may predate link reports)", label(&who)),
    };
    if out == Out::Json {
        let v: Vec<Value> = links.iter().map(|l| json!({"name": label(&l.addr), "addr": addr_str(&l.addr), "rssi": l.rssi, "ratio": l.ratio, "age_ms": l.age_ms})).collect();
        println!("{}", serde_json::to_string_pretty(&json!({"node": label(&who), "addr": addr_str(&who), "neighbours": v}))?);
        return Ok(());
    }
    let id = |a: &Addr| format!("{:02x}{:02x}{:02x}", a[3], a[4], a[5]);
    println!("links of {} ({}, {}), as it hears them:", id(&who), addr_str(&who), label(&who));
    let rows = links.iter().map(|l| vec![id(&l.addr), addr_str(&l.addr), label(&l.addr), format!("{} dBm", l.rssi), pct(l.ratio), ago(l.age_ms)]).collect();
    table(&["ID", "NODE", "NAME", "SIGNAL", "RX", "SEEN"], rows);
    Ok(())
}

fn get_links(d: Option<&str>, opts: &[&str], out: Out) -> Result<()> {
    let ratio = opts.contains(&"--ratio");
    let passive = opts.iter().position(|o| *o == "--passive");
    let devs = open_devs(d)?;
    let nodes = mesh(&devs)?;
    let label = labeller(&devs, &nodes);
    let mut rows: BTreeMap<Addr, Answer> = BTreeMap::new();
    for x in &devs {
        rows.insert(x.info.addr, Answer::Table(x.own_links()?));
    }
    if let Some(i) = passive {
        // listen for the periodic reports nodes send to our meshes (link_report_s), without asking
        let secs: u64 = opts.get(i + 1).and_then(|s| s.parse().ok()).unwrap_or(30);
        eprintln!("listening {secs} s for periodic link reports in our meshes...");
        let end = Instant::now() + Duration::from_secs(secs);
        while Instant::now() < end {
            for x in &devs {
                while let Ok(up) = x.rx.recv_timeout(Duration::from_millis(20)) {
                    if let Up::Event(Event::Links { from, scope, links: Some(l) }, _) = up {
                        if scope > 0 {
                            rows.insert(from, Answer::Table(l));
                        }
                    }
                }
            }
        }
    } else {
        let targets: Vec<(usize, Addr)> = nodes
            .iter()
            .filter(|n| n.local.is_none())
            .map(|n| (devs.iter().position(|x| x.ifname == n.via[0].dev).unwrap_or(0), n.addr))
            .collect();
        rows.extend(query_links(&devs, &targets, Duration::from_millis(1500)));
    }
    // columns: every node that appears anywhere, reporters first
    let mut cols: Vec<Addr> = rows.keys().copied().collect();
    for a in rows.values().filter_map(|r| if let Answer::Table(l) = r { Some(l) } else { None }).flatten().map(|l| l.addr) {
        if !cols.contains(&a) {
            cols.push(a);
        }
    }
    if out == Out::Json {
        let mut links = Vec::new();
        let mut silent = Vec::new();
        for (from, a) in &rows {
            match a {
                Answer::Table(l) => links.extend(l.iter().map(|l| json!({"from": addr_str(from), "to": addr_str(&l.addr), "rssi": l.rssi, "ratio": l.ratio, "age_ms": l.age_ms}))),
                Answer::Refused => silent.push(json!({"node": addr_str(from), "why": "refused"})),
                Answer::Silent => silent.push(json!({"node": addr_str(from), "why": "no answer"})),
            }
        }
        let names: Vec<Value> = cols.iter().map(|a| json!({"addr": addr_str(a), "name": label(a)})).collect();
        println!("{}", serde_json::to_string_pretty(&json!({"nodes": names, "links": links, "unavailable": silent}))?);
        return Ok(());
    }
    // keyed by node id (the OPAL address): names are advertised and may repeat
    let short = |a: &Addr| format!("{:02x}{:02x}{:02x}", a[3], a[4], a[5]);
    let mut head: Vec<String> = vec![format!("FROM \\ HEARS ({})", if ratio { "% beacons received" } else { "dBm" })];
    head.extend(cols.iter().map(short));
    let mut out_rows = Vec::new();
    let mut notes = Vec::new();
    for (from, a) in &rows {
        let mut r = vec![addr_str(from)];
        match a {
            Answer::Table(l) => r.extend(cols.iter().map(|c| {
                if c == from {
                    "—".into()
                } else {
                    l.iter().find(|x| x.addr == *c).map(|x| if ratio { pct(x.ratio) } else { x.rssi.to_string() }).unwrap_or_else(|| "·".into())
                }
            })),
            Answer::Refused => {
                r.push("refused".into());
                notes.push(format!("{} refused: not in a common mesh with us (opal mesh join), or its nbr_report is 0", short(from)));
            }
            Answer::Silent => {
                r.push("no answer".into());
                notes.push(format!("{} did not answer: its firmware may predate link reports (opal update)", short(from)));
            }
        }
        out_rows.push(r);
    }
    let h: Vec<&str> = head.iter().map(|s| s.as_str()).collect();
    let n = h.len();
    table(&h, out_rows.into_iter().map(|mut r| {
        r.resize(n, String::new());
        r
    }).collect());
    for n in &notes {
        println!("{n}");
    }
    println!();
    let local: Vec<Addr> = devs.iter().map(|x| x.info.addr).collect();
    table(&["ID", "NODE", "NAME"], cols.iter().map(|c| {
        let mut name = label(c);
        if local.contains(c) {
            name += " (this pc)";
        }
        vec![short(c), addr_str(c), name]
    }).collect());
    Ok(())
}

fn mesh_key(secret: &str) -> [u8; 16] {
    let h = secret.trim();
    if h.len() == 32 && h.chars().all(|c| c.is_ascii_hexdigit()) {
        let mut k = [0u8; 16];
        for i in 0..16 {
            k[i] = u8::from_str_radix(&h[2 * i..2 * i + 2], 16).unwrap();
        }
        return k;
    }
    use sha2::Digest;
    let d = sha2::Sha256::digest(format!("opal-mesh-key:{h}").as_bytes());
    d[..16].try_into().unwrap()
}

fn mesh_join(d: Option<&str>, secret: &str) -> Result<()> {
    let key = mesh_key(secret);
    for x in open_devs(d)? {
        let r = x.ok(op::MESH_JOIN, &key, "mesh join")?;
        if r.len() >= 5 {
            println!("{}: joined mesh {} in slot {} (kept across reboots)", x.ifname, hex(&r[1..5]), r[0]);
        }
    }
    Ok(())
}

fn mesh_new(d: Option<&str>) -> Result<()> {
    let mut key = [0u8; 16];
    use std::io::Read;
    std::fs::File::open("/dev/urandom")?.read_exact(&mut key)?;
    mesh_join(d, &hex(&key))?;
    println!("key: {}  (share it with the other members: opal mesh join {})", hex(&key), hex(&key));
    Ok(())
}

fn mesh_leave(d: Option<&str>, which: &str) -> Result<()> {
    for x in open_devs(d)? {
        let ms = x.meshes()?;
        let slot = ms.iter().find(|(s, id, _)| s.to_string() == which || hex(id) == which.to_lowercase()).map(|m| m.0);
        match slot {
            Some(s) => {
                x.ok(op::MESH_LEAVE, &[s], "mesh leave")?;
                println!("{}: left mesh slot {s}", x.ifname);
            }
            None => println!("{}: not in mesh '{which}'", x.ifname),
        }
    }
    Ok(())
}

fn get_meshes(d: Option<&str>, out: Out) -> Result<()> {
    let devs = open_devs(d)?;
    let nodes = mesh(&devs)?;
    let mut rows = Vec::new();
    let mut js = Vec::new();
    for x in &devs {
        for (slot, id, members) in x.meshes()? {
            let names: Vec<String> = nodes
                .iter()
                .filter(|n| n.via.iter().any(|v| v.dev == x.ifname && v.meshes & (1 << (slot - 1)) != 0))
                .map(|n| n.label())
                .collect();
            rows.push(vec![x.ifname.clone(), slot.to_string(), hex(&id), members.to_string(), names.join(", ")]);
            js.push(json!({"device": x.ifname, "slot": slot, "id": hex(&id), "members_in_range": members, "members": names}));
        }
    }
    if out == Out::Json {
        println!("{}", serde_json::to_string_pretty(&js)?);
    } else if rows.is_empty() {
        println!("no mesh joined (opal mesh new, or opal mesh join KEY|PASSPHRASE)");
    } else {
        table(&["DEVICE", "SLOT", "MESH ID", "MEMBERS", "IN RANGE"], rows);
    }
    Ok(())
}

fn update(d: Option<&str>, path: &str) -> Result<()> {
    let x = one_dev(d)?;
    let img = std::fs::read(path).with_context(|| path.to_string())?;
    use sha2::Digest;
    let sha: [u8; 32] = sha2::Sha256::digest(&img).into();
    let before = x.info.firmware.clone();
    eprintln!("{}: {} bytes; erasing the other slot", x.ifname, img.len());
    let c = &x.ctl;
    let step = |opc: u8, p: &[u8], t: u64| -> Result<Vec<u8>> {
        match c.cmd(opc, p, Duration::from_secs(t)) {
            Ok((0, r)) => Ok(r),
            Ok((st, r)) if opc == op::OTA_DATA && r.len() >= 4 && st != 0 => Ok(r),
            Ok((st, _)) => bail!("{}", status_str(st)),
            Err(e) => bail!("{e}"),
        }
    };
    step(op::OTA_BEGIN, &(img.len() as u32).to_le_bytes(), 30)?;
    let t0 = Instant::now();
    let (mut off, mut pct) = (0usize, 0);
    while off < img.len() {
        let end = (off + 1024).min(img.len());
        let mut p = (off as u32).to_le_bytes().to_vec();
        p.extend_from_slice(&img[off..end]);
        off = u32::from_le_bytes(step(op::OTA_DATA, &p, 3)?[..4].try_into().unwrap()) as usize;
        if off * 10 / img.len() > pct {
            pct = off * 10 / img.len();
            eprint!("\r{}: {}%", x.ifname, pct * 10);
        }
    }
    eprintln!();
    step(op::OTA_END, &sha, 30)?;
    eprintln!("{}: written and checked in {:.1} s; restarting", x.ifname, t0.elapsed().as_secs_f64());
    let _ = c.cmd(op::REBOOT, &[], Duration::from_secs(2));
    drop(x);
    // opald reconnects to the dongle by itself; ask it what now runs
    let sock = sockets().into_iter().find(|s| d.is_none_or(|w| matches_dev(s, w)));
    let end = Instant::now() + Duration::from_secs(30);
    while Instant::now() < end {
        std::thread::sleep(Duration::from_secs(2));
        if let Some(s) = &sock {
            if let Ok(n) = Dev::open(s) {
                println!("{}: now running {} from {} (was {before})", n.ifname, n.info.firmware, n.info.partition);
                return Ok(());
            }
        }
    }
    println!("updated; the dongle has not answered again yet (check `opal get devices`)");
    Ok(())
}
