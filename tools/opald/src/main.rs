//! opald: the OPAL host daemon, one instance per dongle (docs/architecture.md §5–6).
//!
//!     opald [PORT] [--ifname NAME] [--run-dir DIR] [--no-ipv4]
//!
//! It owns the dongle's USB port (the OPAL HCI, docs/hci.md) and provides:
//!   * IP over OPAL on a TUN interface (default name opal-XXXX, from the end of the dongle's USB serial
//!     number, so it is stable across ports and plug order): MTU 1440; addresses derived from the node's
//!     public key, fd4f:5041:4c00::/64 and 10.0.0.0/8; IP → OPAL address resolution computed from the
//!     neighbour table (no ARP or Neighbor Discovery on the air); unicast → UNITDATA (encrypted,
//!     acknowledged), multicast and broadcast → public GROUP; a received packet whose source address does
//!     not derive from the key of the neighbour that sent it is dropped.
//!   * An HCI socket, RUN_DIR/NAME.sock, for local applications that use the link-layer services directly.
//!     It speaks the HCI itself: opald renumbers confirmation tags, filters service advertisements per
//!     client, and hands every non-IP data unit and neighbour event to every client.
//!   * RUN_DIR/NAME.hosts: the neighbours' addresses and the names they advertise (service "opal.host").
//!
//! Needs CAP_NET_ADMIN (root, or the systemd unit in dist/).

use std::collections::{HashMap, HashSet};
use std::ffi::CString;
use std::fs::File;
use std::io::{Read, Write};
use std::net::{IpAddr, Ipv4Addr, Ipv6Addr};
use std::os::fd::FromRawFd;
use std::os::unix::net::{UnixListener, UnixStream};
use std::sync::atomic::{AtomicU16, AtomicU32, AtomicU64, AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::thread;
use std::time::Duration;

use opal_hci::{
    Addr, Controller, Deframer, Event, NBR_LOST, NBR_NEW, NBR_PRESENT, NBR_UPDATED, PROTO_IPV4, PROTO_IPV6, Up,
    addr_str, frame, group_req, ipv4_of, ipv6_ll_of, ipv6_of, op, svc_id, unitdata_req,
};

// ------------------------------------------------------------------ TUN and addresses (Linux ioctls)

const TUNSETIFF: libc::c_ulong = 0x400454ca;
const IFF_TUN: libc::c_short = 0x0001;
const IFF_NO_PI: libc::c_short = 0x1000;

fn ifreq(name: &str) -> libc::ifreq {
    let mut r: libc::ifreq = unsafe { std::mem::zeroed() };
    for (i, b) in name.bytes().take(libc::IFNAMSIZ - 1).enumerate() {
        r.ifr_name[i] = b as libc::c_char;
    }
    r
}

fn check(r: libc::c_int, what: &str) -> std::io::Result<()> {
    if r < 0 {
        let e = std::io::Error::last_os_error();
        return Err(std::io::Error::new(e.kind(), format!("{what}: {e}")));
    }
    Ok(())
}

fn tun_open(name: &str) -> std::io::Result<File> {
    let p = CString::new("/dev/net/tun").unwrap();
    let fd = unsafe { libc::open(p.as_ptr(), libc::O_RDWR | libc::O_CLOEXEC) };
    check(fd, "open /dev/net/tun")?;
    let mut r = ifreq(name);
    r.ifr_ifru.ifru_flags = IFF_TUN | IFF_NO_PI;
    check(unsafe { libc::ioctl(fd, TUNSETIFF as _, &mut r) }, "TUNSETIFF (needs CAP_NET_ADMIN)")?;
    Ok(unsafe { File::from_raw_fd(fd) })
}

struct NetCfg {
    name: String,
    s4: libc::c_int,
    s6: libc::c_int,
    ifindex: libc::c_int,
}

impl NetCfg {
    fn new(name: &str) -> std::io::Result<NetCfg> {
        let s4 = unsafe { libc::socket(libc::AF_INET, libc::SOCK_DGRAM | libc::SOCK_CLOEXEC, 0) };
        check(s4, "socket")?;
        let s6 = unsafe { libc::socket(libc::AF_INET6, libc::SOCK_DGRAM | libc::SOCK_CLOEXEC, 0) };
        check(s6, "socket6")?;
        let mut r = ifreq(name);
        check(unsafe { libc::ioctl(s4, libc::SIOCGIFINDEX as _, &mut r) }, "SIOCGIFINDEX")?;
        Ok(NetCfg { name: name.into(), s4, s6, ifindex: unsafe { r.ifr_ifru.ifru_ifindex } })
    }

    fn up(&self, mtu: i32) -> std::io::Result<()> {
        let mut r = ifreq(&self.name);
        r.ifr_ifru.ifru_mtu = mtu;
        check(unsafe { libc::ioctl(self.s4, libc::SIOCSIFMTU as _, &mut r) }, "SIOCSIFMTU")?;
        let mut r = ifreq(&self.name);
        check(unsafe { libc::ioctl(self.s4, libc::SIOCGIFFLAGS as _, &mut r) }, "SIOCGIFFLAGS")?;
        unsafe {
            r.ifr_ifru.ifru_flags |= (libc::IFF_UP | libc::IFF_RUNNING | libc::IFF_MULTICAST) as libc::c_short;
        }
        check(unsafe { libc::ioctl(self.s4, libc::SIOCSIFFLAGS as _, &mut r) }, "SIOCSIFFLAGS")
    }

    fn sin(a: Ipv4Addr) -> libc::sockaddr {
        let mut s: libc::sockaddr_in = unsafe { std::mem::zeroed() };
        s.sin_family = libc::AF_INET as _;
        s.sin_addr.s_addr = u32::from_ne_bytes(a.octets());
        unsafe { std::mem::transmute(s) }
    }

    fn set_v4(&self, a: Ipv4Addr) -> std::io::Result<()> {
        let mut r = ifreq(&self.name);
        r.ifr_ifru.ifru_addr = Self::sin(a);
        check(unsafe { libc::ioctl(self.s4, libc::SIOCSIFADDR as _, &mut r) }, "SIOCSIFADDR v4")?;
        let mut r = ifreq(&self.name);
        r.ifr_ifru.ifru_netmask = Self::sin(Ipv4Addr::new(255, 0, 0, 0));
        check(unsafe { libc::ioctl(self.s4, libc::SIOCSIFNETMASK as _, &mut r) }, "SIOCSIFNETMASK")
    }

    fn v6(&self, a: Ipv6Addr, add: bool) -> std::io::Result<()> {
        let mut r: libc::in6_ifreq = unsafe { std::mem::zeroed() };
        r.ifr6_addr.s6_addr = a.octets();
        r.ifr6_prefixlen = 64;
        r.ifr6_ifindex = self.ifindex;
        let req = if add { libc::SIOCSIFADDR } else { libc::SIOCDIFADDR };
        check(unsafe { libc::ioctl(self.s6, req as _, &mut r) }, "SIOCSIFADDR v6")
    }
}

/// A host route to a neighbour through this interface: with two OPAL dongles on one system both interfaces
/// carry the same /64, and the kernel must not send a neighbour's packets to the other dongle.
fn host_route(ifname: &str, a: IpAddr, add: bool) {
    let (fam, plen) = if a.is_ipv6() { ("-6", 128) } else { ("-4", 32) };
    let _ = std::process::Command::new("ip")
        .args([fam, "route", if add { "replace" } else { "del" }, &format!("{a}/{plen}"), "dev", ifname])
        .stderr(std::process::Stdio::null())
        .status();
}

// ------------------------------------------------------------------ state

#[derive(Clone)]
struct Peer {
    v6: Ipv6Addr,
    ll: Ipv6Addr,
    v4: Ipv4Addr,
    pub_key: [u8; 32],
    host: String,
}

#[derive(Default)]
struct Stats {
    tx_uni: AtomicU64,
    tx_group: AtomicU64,
    rx: AtomicU64,
    drop_no_route: AtomicU64,
    drop_spoofed: AtomicU64,
    drop_filtered: AtomicU64,
}

/// A local client. Its frames go through a queue to a writer thread of its own, so a client that does
/// not read can never stall the daemon (and with it the controller's USB): when its queue is full, frames
/// for it are dropped, and only for it.
struct Client {
    tx: mpsc::SyncSender<Vec<u8>>,
    queued: Arc<AtomicUsize>, // frames waiting for this client's writer
    subs: HashSet<u32>,
    sub_all: bool,
}

const CLIENT_QUEUE: usize = 1024; // frames
/// Slots kept for replies and confirmations: a client that does not read its indications fills the queue
/// with them, and must still get the answer to its next command.
const CLIENT_RESERVED: usize = 64;

impl Client {
    /// A reply or a confirmation. False once the client is gone.
    fn send(&self, f: Vec<u8>) -> bool {
        self.queued.fetch_add(1, Ordering::Relaxed);
        match self.tx.try_send(f) {
            Ok(()) => true,
            Err(e) => {
                self.queued.fetch_sub(1, Ordering::Relaxed);
                !matches!(e, mpsc::TrySendError::Disconnected(_))
            }
        }
    }

    /// An indication: dropped for this client when its queue is nearly full.
    fn indicate(&self, f: Vec<u8>) -> bool {
        if self.queued.load(Ordering::Relaxed) >= CLIENT_QUEUE - CLIENT_RESERVED {
            return true;
        }
        self.send(f)
    }
}

struct Daemon {
    ctl: Controller,
    tun: File,
    net: NetCfg,
    v4: bool,
    me: Mutex<(Ipv6Addr, Ipv6Addr, Ipv4Addr, [u8; 32])>,
    peers: Mutex<HashMap<Addr, Peer>>,
    by_ip: Mutex<HashMap<IpAddr, Addr>>,
    services: Mutex<HashMap<Addr, Vec<(u32, Vec<u8>)>>>,
    clients: Mutex<HashMap<u32, Client>>,
    tags: Mutex<HashMap<u16, (u32, u16)>>,
    next_tag: AtomicU16,
    next_client: AtomicU32,
    stats: Stats,
    run_base: String, // RUN_DIR/NAME
}

const SVC_HOST: &str = "opal.host";

fn host_of(services: &[(u32, Vec<u8>)]) -> String {
    services
        .iter()
        .find(|(id, _)| *id == svc_id(SVC_HOST))
        .map(|(_, d)| String::from_utf8_lossy(d).chars().filter(|c| c.is_ascii_alphanumeric() || *c == '-').collect())
        .unwrap_or_default()
}

impl Daemon {
    fn log(&self, s: String) {
        println!("[{}] {s}", self.net.name);
    }

    fn write_hosts(&self) {
        let peers = self.peers.lock().unwrap();
        let mut s = String::from("# written by opald: OPAL neighbours on this interface\n");
        for (a, p) in peers.iter() {
            let name = if p.host.is_empty() { format!("opal-{}", addr_str(a).replace(':', "")) } else { p.host.clone() };
            s += &format!("{}\t{}\n", p.v6, name);
            if self.v4 {
                s += &format!("{}\t{}\n", p.v4, name);
            }
        }
        let _ = std::fs::write(format!("{}.hosts", self.run_base), s);
    }

    fn add_peer(&self, a: Addr, pub_key: [u8; 32]) {
        {
            let mut peers = self.peers.lock().unwrap();
            if peers.get(&a).is_some_and(|p| p.pub_key == pub_key) {
                return;
            }
            let host = self.services.lock().unwrap().get(&a).map(|s| host_of(s)).unwrap_or_default();
            let p = Peer { v6: ipv6_of(&pub_key), ll: ipv6_ll_of(&pub_key), v4: ipv4_of(&pub_key), pub_key, host };
            let mut by_ip = self.by_ip.lock().unwrap();
            if let Some(old) = peers.get(&a) {
                by_ip.remove(&IpAddr::V6(old.v6));
                by_ip.remove(&IpAddr::V6(old.ll));
                host_route(&self.net.name, IpAddr::V6(old.v6), false);
                host_route(&self.net.name, IpAddr::V4(old.v4), false);
                by_ip.remove(&IpAddr::V4(old.v4));
            }
            if let Some(&other) = by_ip.get(&IpAddr::V4(p.v4)) {
                if other != a {
                    self.log(format!("IPv4 collision: {} and {} both derive {}", addr_str(&other), addr_str(&a), p.v4));
                }
            }
            by_ip.insert(IpAddr::V6(p.v6), a);
            by_ip.insert(IpAddr::V6(p.ll), a);
            by_ip.insert(IpAddr::V4(p.v4), a);
            self.log(format!("neighbour {}  {}  {}", addr_str(&a), p.v6, p.v4));
            host_route(&self.net.name, IpAddr::V6(p.v6), true);
            if self.v4 {
                host_route(&self.net.name, IpAddr::V4(p.v4), true);
            }
            peers.insert(a, p);
        }
        self.write_hosts();
    }

    fn drop_peer(&self, a: &Addr) {
        if let Some(p) = self.peers.lock().unwrap().remove(a) {
            let mut by_ip = self.by_ip.lock().unwrap();
            by_ip.remove(&IpAddr::V6(p.v6));
            by_ip.remove(&IpAddr::V6(p.ll));
            by_ip.remove(&IpAddr::V4(p.v4));
            host_route(&self.net.name, IpAddr::V6(p.v6), false);
            host_route(&self.net.name, IpAddr::V4(p.v4), false);
            self.log(format!("neighbour {} lost", addr_str(a)));
        }
        self.services.lock().unwrap().remove(a);
        self.write_hosts();
    }

    fn set_my_addresses(&self, pub_key: [u8; 32]) -> std::io::Result<()> {
        let (v6, ll, v4) = (ipv6_of(&pub_key), ipv6_ll_of(&pub_key), ipv4_of(&pub_key));
        let mut me = self.me.lock().unwrap();
        if me.3 == pub_key {
            return Ok(());
        }
        if me.3 != [0; 32] {
            let _ = self.net.v6(me.0, false);
            let _ = self.net.v6(me.1, false);
        }
        self.net.v6(v6, true)?;
        self.net.v6(ll, true)?;
        if self.v4 {
            self.net.set_v4(v4)?;
        }
        *me = (v6, ll, v4, pub_key);
        self.log(format!("addresses {v6}/64{}", if self.v4 { format!(", {v4}/8") } else { String::new() }));
        Ok(())
    }

    // -------------------------------------------------------------- IP out: TUN -> OPAL

    fn route_out(&self, pkt: &[u8]) {
        if pkt.is_empty() {
            return;
        }
        let (proto, dst, mcast) = match pkt[0] >> 4 {
            6 if pkt.len() >= 40 => {
                // MLD (behind a hop-by-hop header) and router solicitations only cost airtime here
                let nh = pkt[6];
                if nh == 0 || (nh == 58 && pkt.len() > 40 && pkt[40] == 133) {
                    self.stats.drop_filtered.fetch_add(1, Ordering::Relaxed);
                    return;
                }
                let d = Ipv6Addr::from(<[u8; 16]>::try_from(&pkt[24..40]).unwrap());
                (PROTO_IPV6, IpAddr::V6(d), d.is_multicast())
            }
            4 if pkt.len() >= 20 && self.v4 => {
                if pkt[9] == 2 {
                    self.stats.drop_filtered.fetch_add(1, Ordering::Relaxed); // IGMP
                    return;
                }
                let d = Ipv4Addr::new(pkt[16], pkt[17], pkt[18], pkt[19]);
                let bcast = d.is_broadcast() || d == Ipv4Addr::new(10, 255, 255, 255);
                (PROTO_IPV4, IpAddr::V4(d), d.is_multicast() || bcast)
            }
            _ => return,
        };
        if pkt.len() > opal_hci::MTU {
            self.stats.drop_filtered.fetch_add(1, Ordering::Relaxed);
            return;
        }
        if mcast {
            self.stats.tx_group.fetch_add(1, Ordering::Relaxed);
            let _ = self.ctl.send(&group_req(true, proto, pkt));
            return;
        }
        let Some(a) = self.by_ip.lock().unwrap().get(&dst).copied() else {
            self.stats.drop_no_route.fetch_add(1, Ordering::Relaxed);
            return;
        };
        self.stats.tx_uni.fetch_add(1, Ordering::Relaxed);
        let _ = self.ctl.send(&unitdata_req(0, &a, proto, pkt));
    }

    // -------------------------------------------------------------- IP in: OPAL -> TUN

    fn deliver(&self, src: &Addr, proto: u16, sdu: &[u8]) {
        let Some(p) = self.peers.lock().unwrap().get(src).cloned() else {
            self.stats.drop_spoofed.fetch_add(1, Ordering::Relaxed);
            return;
        };
        let ok = match proto {
            PROTO_IPV6 => sdu.len() >= 40 && sdu[0] >> 4 == 6 && (sdu[8..24] == p.v6.octets() || sdu[8..24] == p.ll.octets()),
            PROTO_IPV4 => self.v4 && sdu.len() >= 20 && sdu[0] >> 4 == 4 && sdu[12..16] == p.v4.octets(),
            _ => false,
        };
        if !ok {
            self.stats.drop_spoofed.fetch_add(1, Ordering::Relaxed);
            return;
        }
        self.stats.rx.fetch_add(1, Ordering::Relaxed);
        let _ = (&self.tun).write(sdu);
    }

    // -------------------------------------------------------------- local clients

    fn to_clients(&self, raw: &[u8]) {
        let f = frame(raw);
        self.clients.lock().unwrap().retain(|_, c| c.indicate(f.clone()));
    }

    fn svc_to_client(c: &mut Client, addr: &Addr, svcs: &[(u32, Vec<u8>)], force: bool) -> bool {
        let keep: Vec<&(u32, Vec<u8>)> = svcs.iter().filter(|(id, _)| c.sub_all || c.subs.contains(id)).collect();
        if keep.is_empty() && !force {
            return true;
        }
        let mut p = vec![0x85];
        p.extend_from_slice(addr);
        p.push(keep.len() as u8);
        for (id, d) in keep {
            p.extend_from_slice(&id.to_be_bytes());
            p.push(d.len() as u8);
            p.extend_from_slice(d);
        }
        if force { c.send(frame(&p)) } else { c.indicate(frame(&p)) } // forced: the answer to a query
    }

    fn on_event(&self, ev: Event, raw: Vec<u8>) {
        match ev {
            Event::UnitData { src, proto, sdu, .. } | Event::Group { src, proto, sdu, .. }
                if proto == PROTO_IPV6 || proto == PROTO_IPV4 =>
            {
                self.deliver(&src, proto, &sdu)
            }
            Event::Conf { tag, delivered } => {
                let Some((cid, ctag)) = self.tags.lock().unwrap().remove(&tag) else { return };
                let mut p = vec![0x81];
                p.extend_from_slice(&ctag.to_le_bytes());
                p.push(delivered as u8);
                if let Some(c) = self.clients.lock().unwrap().get_mut(&cid) {
                    c.send(frame(&p));
                }
            }
            Event::Nbr(n) => {
                match n.event {
                    NBR_NEW | NBR_PRESENT | NBR_UPDATED => self.add_peer(n.addr, n.pub_key),
                    NBR_LOST => self.drop_peer(&n.addr),
                    _ => {}
                }
                self.to_clients(&raw);
            }
            Event::Svc { addr, services } => {
                if let Some(p) = self.peers.lock().unwrap().get_mut(&addr) {
                    p.host = host_of(&services);
                }
                self.write_hosts();
                let had = self.services.lock().unwrap().insert(addr, services.clone()).is_some();
                self.clients.lock().unwrap().retain(|_, c| Self::svc_to_client(c, &addr, &services, had));
            }
            Event::Boot { reason } => {
                self.to_clients(&raw); // clients re-register their own services
                self.controller_restarted(reason);
            }
            _ => self.to_clients(&raw), // other protocols, channel and contact events
        }
    }

    /// What the controller must hear from us after it starts: attach, every service, our host name; then
    /// the neighbour table, which rebuilds routes and the hosts file.
    fn controller_setup(&self) -> std::io::Result<()> {
        self.ctl.ok(op::ATTACH, &[])?;
        self.ctl.ok(op::SVC_SUBSCRIBE, &u32::MAX.to_be_bytes())?;
        let host: String = std::fs::read_to_string("/proc/sys/kernel/hostname").unwrap_or_default().trim().chars().take(32).collect();
        if !host.is_empty() {
            let mut p = svc_id(SVC_HOST).to_be_bytes().to_vec();
            p.extend_from_slice(host.as_bytes());
            let _ = self.ctl.ok(op::SVC_REGISTER, &p);
        }
        let _ = self.ctl.ok(op::NBR_LIST, &[]);
        Ok(())
    }

    /// The controller restarted (update, crash, watchdog): what it told us before is void.
    fn controller_restarted(&self, reason: u8) {
        self.log(format!("controller restarted (reset reason {reason}); setting it up again"));
        let peers: Vec<Addr> = self.peers.lock().unwrap().keys().copied().collect();
        for a in peers {
            self.drop_peer(&a);
        }
        self.services.lock().unwrap().clear();
        self.write_hosts();
        if let Err(e) = self.controller_setup() {
            self.log(format!("setup after restart: {e}"));
        }
    }

    fn client(self: &Arc<Self>, s: UnixStream) {
        let id = self.next_client.fetch_add(1, Ordering::Relaxed);
        let Ok(mut w) = s.try_clone() else { return };
        let (tx, rx) = mpsc::sync_channel::<Vec<u8>>(CLIENT_QUEUE);
        let queued = Arc::new(AtomicUsize::new(0));
        let q = queued.clone();
        thread::spawn(move || {
            for f in rx {
                q.fetch_sub(1, Ordering::Relaxed);
                if w.write_all(&f).is_err() {
                    break;
                }
            }
            let _ = w.shutdown(std::net::Shutdown::Both); // ends the reader too
        });
        self.clients.lock().unwrap().insert(id, Client { tx, queued, subs: HashSet::new(), sub_all: false });
        let mut r = s;
        let mut d = Deframer::default();
        let mut buf = [0u8; 4096];
        while let Ok(n) = r.read(&mut buf) {
            if n == 0 {
                break;
            }
            for p in d.push(&buf[..n]) {
                self.client_packet(id, p);
            }
        }
        self.clients.lock().unwrap().remove(&id);
    }

    fn reply(&self, cid: u32, opc: u8, seq: u8, st: i8, body: &[u8]) {
        let mut p = vec![0x80, opc, seq, st as u8];
        p.extend_from_slice(body);
        if let Some(c) = self.clients.lock().unwrap().get_mut(&cid) {
            c.send(frame(&p));
        }
    }

    fn client_packet(&self, cid: u32, mut p: Vec<u8>) {
        match p[0] {
            0x40 if p.len() >= 11 => {
                let ctag = u16::from_le_bytes([p[1], p[2]]);
                if ctag != 0 {
                    let mut t = self.next_tag.fetch_add(1, Ordering::Relaxed);
                    if t == 0 {
                        t = self.next_tag.fetch_add(1, Ordering::Relaxed);
                    }
                    self.tags.lock().unwrap().insert(t, (cid, ctag));
                    p[1..3].copy_from_slice(&t.to_le_bytes());
                }
                let _ = self.ctl.send(&p);
            }
            0x41 => {
                let _ = self.ctl.send(&p);
            }
            0x01..=0x3F if p.len() >= 2 => {
                let (opc, seq) = (p[0], p[1]);
                let params = &p[2..];
                match opc {
                    op::ATTACH => self.reply(cid, opc, seq, 0, &[]),
                    op::SVC_SUBSCRIBE | op::SVC_UNSUBSCRIBE if params.len() == 4 => {
                        let sid = u32::from_be_bytes(params.try_into().unwrap());
                        let add = opc == op::SVC_SUBSCRIBE;
                        if let Some(c) = self.clients.lock().unwrap().get_mut(&cid) {
                            if sid == u32::MAX {
                                c.sub_all = add;
                                if !add {
                                    c.subs.clear();
                                }
                            } else if add {
                                c.subs.insert(sid);
                            } else {
                                c.subs.remove(&sid);
                            }
                        }
                        self.reply(cid, opc, seq, 0, &[]);
                        if add {
                            // what is already known, so a late subscriber does not wait for a change
                            let known = self.services.lock().unwrap().clone();
                            if let Some(c) = self.clients.lock().unwrap().get_mut(&cid) {
                                for (a, s) in known {
                                    Self::svc_to_client(c, &a, &s, false);
                                }
                            }
                        }
                    }
                    _ => {
                        let timeout = if opc == op::OTA_BEGIN || opc == op::OTA_END { 30 } else { 5 };
                        match self.ctl.cmd(opc, params, Duration::from_secs(timeout)) {
                            Ok((st, body)) => self.reply(cid, opc, seq, st, &body),
                            Err(_) => self.reply(cid, opc, seq, -6, &[]),
                        }
                    }
                }
            }
            _ => {}
        }
    }
}

// ------------------------------------------------------------------ main

fn main() {
    if let Err(e) = run() {
        eprintln!("opald: {e}");
        std::process::exit(1);
    }
}

fn run() -> std::io::Result<()> {
    let mut port = None;
    let mut ifname = None;
    let mut run_dir = None;
    let mut v4 = true;
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        match a.as_str() {
            "--ifname" => ifname = args.next(),
            "--run-dir" => run_dir = args.next(),
            "--no-ipv4" => v4 = false,
            "-h" | "--help" => {
                println!("usage: opald [PORT] [--ifname NAME] [--run-dir DIR] [--no-ipv4]");
                return Ok(());
            }
            _ => port = Some(a),
        }
    }
    let ports = opal_hci::usb_ports();
    let port = port.or_else(|| ports.first().map(|p| p.0.clone())).ok_or_else(|| std::io::Error::other("no OPAL dongle found"))?;
    let port = std::fs::canonicalize(&port).map(|p| p.to_string_lossy().to_string()).unwrap_or(port);
    let serial = ports.iter().find(|p| p.0 == port).map(|p| p.1.clone()).unwrap_or_default();

    let (ctl, rx) = Controller::open(&port)?;
    let info = match ctl.info() {
        Ok(i) if i.api == 2 => i,
        Ok(i) => {
            eprintln!("opald: {port}: HCI api {} (opald speaks 2): update the dongle", i.api);
            std::process::exit(3);
        }
        Err(e) => {
            eprintln!("opald: {port}: not an OPAL controller ({e})");
            std::process::exit(3);
        }
    };
    let ifname = ifname.unwrap_or_else(|| {
        let hexs: String = serial.chars().filter(|c| c.is_ascii_hexdigit()).collect::<String>().to_lowercase();
        let tail = if hexs.len() >= 4 { hexs[hexs.len() - 4..].to_string() } else { addr_str(&info.addr).replace(':', "")[8..].to_string() };
        format!("opal-{tail}")
    });
    let run_dir = run_dir.unwrap_or_else(|| {
        if std::fs::create_dir_all("/run/opal").is_ok() {
            "/run/opal".into()
        } else {
            format!("{}/opal", std::env::var("XDG_RUNTIME_DIR").unwrap_or_else(|_| "/tmp".into()))
        }
    });
    std::fs::create_dir_all(&run_dir)?;

    let tun = tun_open(&ifname)?;
    // addresses come from the key: no kernel-generated link-local, no router solicitations
    let _ = std::fs::write(format!("/proc/sys/net/ipv6/conf/{ifname}/addr_gen_mode"), "1");
    let _ = std::fs::write(format!("/proc/sys/net/ipv6/conf/{ifname}/router_solicitations"), "0");
    let net = NetCfg::new(&ifname)?;
    net.up(opal_hci::MTU as i32)?;
    let d = Arc::new(Daemon {
        ctl: ctl.clone(),
        tun,
        net,
        v4,
        me: Mutex::new((Ipv6Addr::UNSPECIFIED, Ipv6Addr::UNSPECIFIED, Ipv4Addr::UNSPECIFIED, [0; 32])),
        peers: Mutex::new(HashMap::new()),
        by_ip: Mutex::new(HashMap::new()),
        services: Mutex::new(HashMap::new()),
        clients: Mutex::new(HashMap::new()),
        tags: Mutex::new(HashMap::new()),
        next_tag: AtomicU16::new(1),
        next_client: AtomicU32::new(1),
        stats: Stats::default(),
        run_base: format!("{run_dir}/{ifname}"),
    });
    d.log(format!("on {port}: {} rev {}, firmware {}, OPAL address {}", info.chip, info.rev, info.firmware, addr_str(&info.addr)));
    d.set_my_addresses(info.pub_key)?;

    d.controller_setup()?;

    // TUN -> OPAL
    {
        let d = d.clone();
        thread::spawn(move || {
            let mut buf = vec![0u8; 2048];
            loop {
                match (&d.tun).read(&mut buf) {
                    Ok(n) => d.route_out(&buf[..n]),
                    Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
                    Err(e) => {
                        eprintln!("tun read: {e}");
                        std::process::exit(1);
                    }
                }
            }
        });
    }
    // follow key rotation (privacy), write counters
    {
        let d = d.clone();
        thread::spawn(move || loop {
            thread::sleep(Duration::from_secs(10));
            if let Ok(i) = d.ctl.info() {
                let _ = d.set_my_addresses(i.pub_key);
            }
            let s = &d.stats;
            let line = format!(
                "tx_unicast {} tx_group {} rx {} drop_no_route {} drop_spoofed {} drop_filtered {}\n",
                s.tx_uni.load(Ordering::Relaxed),
                s.tx_group.load(Ordering::Relaxed),
                s.rx.load(Ordering::Relaxed),
                s.drop_no_route.load(Ordering::Relaxed),
                s.drop_spoofed.load(Ordering::Relaxed),
                s.drop_filtered.load(Ordering::Relaxed)
            );
            let _ = std::fs::write(format!("{}.stats", d.run_base), line);
        });
    }
    // local applications
    {
        let path = format!("{}.sock", d.run_base);
        let _ = std::fs::remove_file(&path);
        let l = UnixListener::bind(&path)?;
        // local users may use the link; tighten with a group when the mesh carries more than tests
        let _ = std::fs::set_permissions(&path, std::os::unix::fs::PermissionsExt::from_mode(0o666));
        d.log(format!("HCI socket {path}"));
        let d = d.clone();
        thread::spawn(move || {
            for s in l.incoming().flatten() {
                let d = d.clone();
                thread::spawn(move || d.client(s));
            }
        });
    }
    // controller events
    for up in rx {
        match up {
            Up::Event(ev, raw) => d.on_event(ev, raw),
            Up::Closed => return Err(std::io::Error::other(format!("{port}: controller gone"))),
        }
    }
    Ok(())
}
