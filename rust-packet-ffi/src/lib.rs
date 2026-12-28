use std::{
    cell::RefCell,
    collections::{BTreeSet, HashMap, VecDeque},
    ffi::{c_char, CStr, CString},
    net::{IpAddr, Ipv6Addr, SocketAddr},
    panic::{catch_unwind, AssertUnwindSafe},
    ptr,
    sync::atomic::{AtomicU64, Ordering},
    sync::{Arc, Mutex, Once, OnceLock},
    time::{Duration, Instant},
};

use rustls::{
    client::{
        danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier},
        ClientSessionStore, Tls12ClientSessionValue, Tls13ClientSessionValue,
    },
    pki_types::{CertificateDer, PrivateKeyDer, ServerName, UnixTime},
    DigitallySignedStruct, NamedGroup, SignatureScheme,
};

const QPF_LIBRARY_NOQ: u32 = 2;
const ALPN: &[u8] = b"perf";
const MAX_DATAGRAMS: usize = 1;
const MAX_PROTO_DRIVE_PASSES: usize = 256;

#[repr(C)]
pub struct QpfAddr {
    ip: [u8; 16],
    port: u16,
}

#[repr(C)]
pub struct QpfConfig {
    library: u32,
    is_server: bool,
    local_addr: QpfAddr,
    cert_path: *const c_char,
    key_path: *const c_char,
    chain_path: *const c_char,
    tls_verify_peer: bool,
    use_bbr: bool,
    connection_window: u64,
    stream_window: u64,
    max_bidi_streams: u64,
    max_uni_streams: u64,
    idle_timeout_ms: u64,
    udp_payload_size: u32,
    now_us: u64,
    max_paths: u32,
}

#[allow(non_camel_case_types)]
pub struct qpf_engine_t {
    engine: Engine,
}

enum Engine {
    Noq(noq_engine::NoqEngine),
}

trait PacketEngine {
    fn connect(&mut self, remote: SocketAddr, now_us: u64) -> Result<u64, String>;
    fn accept_connection(&mut self) -> Option<u64>;
    fn is_connected(&mut self, conn_id: u64, now_us: u64) -> Result<bool, String>;
    fn receive(&mut self, remote: SocketAddr, data: &[u8], now_us: u64) -> Result<(), String>;
    fn poll_transmit(
        &mut self,
        now_us: u64,
        out: &mut [u8],
    ) -> Result<Option<(SocketAddr, usize)>, String>;
    fn next_timeout_us(&mut self, now_us: u64) -> Result<Option<u64>, String>;
    fn on_timeout(&mut self, now_us: u64) -> Result<(), String>;
    fn export_resumption_state(
        &mut self,
        _conn_id: u64,
        _now_us: u64,
        _out: &mut Vec<u8>,
    ) -> Result<bool, String> {
        Ok(true)
    }
    fn import_resumption_state(
        &mut self,
        _data: &[u8],
        _use_zero_rtt: bool,
        _now_us: u64,
    ) -> Result<bool, String> {
        Ok(true)
    }
    fn connection_resumed(&mut self, _conn_id: u64, _now_us: u64) -> Result<bool, String> {
        Ok(false)
    }
    fn zero_rtt_attempted(&mut self, _conn_id: u64, _now_us: u64) -> Result<bool, String> {
        Ok(false)
    }
    fn zero_rtt_accepted(&mut self, _conn_id: u64, _now_us: u64) -> Result<bool, String> {
        Ok(false)
    }
    fn zero_rtt_rejected(&mut self, _conn_id: u64, _now_us: u64) -> Result<bool, String> {
        Ok(false)
    }
    /// Opens a path to `remote`. `false`: the peer has not yet issued what the
    /// path needs (connection IDs, path ID credit); call again later.
    fn open_path(&mut self, conn_id: u64, remote: SocketAddr, now_us: u64)
        -> Result<bool, String>;
    /// `None` if multipath was not negotiated, else the number of paths
    /// established after the first one.
    fn extra_paths(&mut self, conn_id: u64, now_us: u64) -> Result<Option<u64>, String>;
    fn open_bidi(&mut self, conn_id: u64, now_us: u64) -> Result<Option<u64>, String>;
    fn accept_bidi(&mut self, conn_id: u64, now_us: u64) -> Result<Option<u64>, String>;
    fn stream_send(
        &mut self,
        conn_id: u64,
        stream_id: u64,
        data: &[u8],
        now_us: u64,
    ) -> Result<usize, String>;
    fn stream_recv(
        &mut self,
        conn_id: u64,
        stream_id: u64,
        out: &mut [u8],
        now_us: u64,
    ) -> Result<(usize, bool), String>;
    fn stream_finish(&mut self, conn_id: u64, stream_id: u64, now_us: u64) -> Result<(), String>;
    fn datagram_send(&mut self, _conn_id: u64, _data: &[u8], _now_us: u64) -> Result<bool, String> {
        Err("QUIC DATAGRAM is not exposed by this packet engine".into())
    }
    fn datagram_recv(
        &mut self,
        _conn_id: u64,
        _out: &mut [u8],
        _now_us: u64,
    ) -> Result<Option<usize>, String> {
        Err("QUIC DATAGRAM is not exposed by this packet engine".into())
    }
}

impl PacketEngine for Engine {
    fn connect(&mut self, remote: SocketAddr, now_us: u64) -> Result<u64, String> {
        match self {
            Self::Noq(engine) => engine.connect(remote, now_us),
        }
    }

    fn accept_connection(&mut self) -> Option<u64> {
        match self {
            Self::Noq(engine) => engine.accept_connection(),
        }
    }

    fn is_connected(&mut self, conn_id: u64, now_us: u64) -> Result<bool, String> {
        match self {
            Self::Noq(engine) => engine.is_connected(conn_id, now_us),
        }
    }

    fn receive(&mut self, remote: SocketAddr, data: &[u8], now_us: u64) -> Result<(), String> {
        match self {
            Self::Noq(engine) => engine.receive(remote, data, now_us),
        }
    }

    fn poll_transmit(
        &mut self,
        now_us: u64,
        out: &mut [u8],
    ) -> Result<Option<(SocketAddr, usize)>, String> {
        match self {
            Self::Noq(engine) => engine.poll_transmit(now_us, out),
        }
    }

    fn next_timeout_us(&mut self, now_us: u64) -> Result<Option<u64>, String> {
        match self {
            Self::Noq(engine) => engine.next_timeout_us(now_us),
        }
    }

    fn on_timeout(&mut self, now_us: u64) -> Result<(), String> {
        match self {
            Self::Noq(engine) => engine.on_timeout(now_us),
        }
    }

    fn export_resumption_state(
        &mut self,
        conn_id: u64,
        now_us: u64,
        out: &mut Vec<u8>,
    ) -> Result<bool, String> {
        match self {
            Self::Noq(engine) => engine.export_resumption_state(conn_id, now_us, out),
        }
    }

    fn import_resumption_state(
        &mut self,
        data: &[u8],
        use_zero_rtt: bool,
        now_us: u64,
    ) -> Result<bool, String> {
        match self {
            Self::Noq(engine) => engine.import_resumption_state(data, use_zero_rtt, now_us),
        }
    }

    fn connection_resumed(&mut self, conn_id: u64, now_us: u64) -> Result<bool, String> {
        match self {
            Self::Noq(engine) => engine.connection_resumed(conn_id, now_us),
        }
    }

    fn zero_rtt_attempted(&mut self, conn_id: u64, now_us: u64) -> Result<bool, String> {
        match self {
            Self::Noq(engine) => engine.zero_rtt_attempted(conn_id, now_us),
        }
    }

    fn zero_rtt_accepted(&mut self, conn_id: u64, now_us: u64) -> Result<bool, String> {
        match self {
            Self::Noq(engine) => engine.zero_rtt_accepted(conn_id, now_us),
        }
    }

    fn zero_rtt_rejected(&mut self, conn_id: u64, now_us: u64) -> Result<bool, String> {
        match self {
            Self::Noq(engine) => engine.zero_rtt_rejected(conn_id, now_us),
        }
    }

    fn open_path(
        &mut self,
        conn_id: u64,
        remote: SocketAddr,
        now_us: u64,
    ) -> Result<bool, String> {
        match self {
            Self::Noq(engine) => engine.open_path(conn_id, remote, now_us),
        }
    }

    fn extra_paths(&mut self, conn_id: u64, now_us: u64) -> Result<Option<u64>, String> {
        match self {
            Self::Noq(engine) => engine.extra_paths(conn_id, now_us),
        }
    }

    fn open_bidi(&mut self, conn_id: u64, now_us: u64) -> Result<Option<u64>, String> {
        match self {
            Self::Noq(engine) => engine.open_bidi(conn_id, now_us),
        }
    }

    fn accept_bidi(&mut self, conn_id: u64, now_us: u64) -> Result<Option<u64>, String> {
        match self {
            Self::Noq(engine) => engine.accept_bidi(conn_id, now_us),
        }
    }

    fn stream_send(
        &mut self,
        conn_id: u64,
        stream_id: u64,
        data: &[u8],
        now_us: u64,
    ) -> Result<usize, String> {
        match self {
            Self::Noq(engine) => engine.stream_send(conn_id, stream_id, data, now_us),
        }
    }

    fn stream_recv(
        &mut self,
        conn_id: u64,
        stream_id: u64,
        out: &mut [u8],
        now_us: u64,
    ) -> Result<(usize, bool), String> {
        match self {
            Self::Noq(engine) => engine.stream_recv(conn_id, stream_id, out, now_us),
        }
    }

    fn stream_finish(&mut self, conn_id: u64, stream_id: u64, now_us: u64) -> Result<(), String> {
        match self {
            Self::Noq(engine) => engine.stream_finish(conn_id, stream_id, now_us),
        }
    }

    fn datagram_send(&mut self, conn_id: u64, data: &[u8], now_us: u64) -> Result<bool, String> {
        match self {
            Self::Noq(engine) => engine.datagram_send(conn_id, data, now_us),
        }
    }

    fn datagram_recv(
        &mut self,
        conn_id: u64,
        out: &mut [u8],
        now_us: u64,
    ) -> Result<Option<usize>, String> {
        match self {
            Self::Noq(engine) => engine.datagram_recv(conn_id, out, now_us),
        }
    }
}

#[derive(Debug)]
struct NoVerifier;

impl ServerCertVerifier for NoVerifier {
    fn verify_server_cert(
        &self,
        _end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        Ok(ServerCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }

    fn verify_tls13_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        vec![
            SignatureScheme::ECDSA_NISTP256_SHA256,
            SignatureScheme::ECDSA_NISTP384_SHA384,
            SignatureScheme::ED25519,
            SignatureScheme::RSA_PSS_SHA256,
            SignatureScheme::RSA_PSS_SHA384,
            SignatureScheme::RSA_PSS_SHA512,
        ]
    }
}

thread_local! {
    static LAST_ERROR: RefCell<Option<CString>> = const { RefCell::new(None) };
}

static RUSTLS_PROVIDER: Once = Once::new();
static NO_VERIFIER: OnceLock<Arc<NoVerifier>> = OnceLock::new();
static RUSTLS_NO_VERIFY_RESUMPTION: OnceLock<Arc<ObservedClientSessionStore>> = OnceLock::new();
static RUSTLS_VERIFY_RESUMPTION: OnceLock<Arc<ObservedClientSessionStore>> = OnceLock::new();
static RUSTLS_CLIENT_CONFIGS: OnceLock<
    Mutex<HashMap<ClientTlsConfigKey, Arc<rustls::ClientConfig>>>,
> = OnceLock::new();

#[derive(Clone, Debug, Eq, Hash, PartialEq)]
struct ClientTlsConfigKey {
    verify: bool,
    certs: Vec<Vec<u8>>,
}

#[derive(Debug)]
struct ObservedClientSessionStore {
    capacity: usize,
    kx_hints: Mutex<HashMap<ServerName<'static>, NamedGroup>>,
    tls12_sessions: Mutex<HashMap<ServerName<'static>, Tls12ClientSessionValue>>,
    tls13_tickets: Mutex<HashMap<ServerName<'static>, VecDeque<Tls13ClientSessionValue>>>,
    tls13_inserted: AtomicU64,
    tls13_early_inserted: AtomicU64,
    tls13_taken: AtomicU64,
    tls13_early_taken: AtomicU64,
}

impl ObservedClientSessionStore {
    fn new(capacity: usize) -> Self {
        Self {
            capacity,
            kx_hints: Mutex::new(HashMap::new()),
            tls12_sessions: Mutex::new(HashMap::new()),
            tls13_tickets: Mutex::new(HashMap::new()),
            tls13_inserted: AtomicU64::new(0),
            tls13_early_inserted: AtomicU64::new(0),
            tls13_taken: AtomicU64::new(0),
            tls13_early_taken: AtomicU64::new(0),
        }
    }

    fn inserted(&self) -> u64 {
        self.tls13_inserted.load(Ordering::Relaxed)
    }

    fn early_inserted(&self) -> u64 {
        self.tls13_early_inserted.load(Ordering::Relaxed)
    }

    fn taken(&self) -> u64 {
        self.tls13_taken.load(Ordering::Relaxed)
    }

    fn early_taken(&self) -> u64 {
        self.tls13_early_taken.load(Ordering::Relaxed)
    }

}

impl ClientSessionStore for ObservedClientSessionStore {
    fn set_kx_hint(&self, server_name: ServerName<'static>, group: NamedGroup) {
        self.kx_hints
            .lock()
            .expect("rustls kx hint cache poisoned")
            .insert(server_name, group);
    }

    fn kx_hint(&self, server_name: &ServerName<'_>) -> Option<NamedGroup> {
        self.kx_hints
            .lock()
            .expect("rustls kx hint cache poisoned")
            .get(server_name)
            .cloned()
    }

    fn set_tls12_session(&self, server_name: ServerName<'static>, value: Tls12ClientSessionValue) {
        self.tls12_sessions
            .lock()
            .expect("rustls tls12 cache poisoned")
            .insert(server_name, value);
    }

    fn tls12_session(&self, server_name: &ServerName<'_>) -> Option<Tls12ClientSessionValue> {
        self.tls12_sessions
            .lock()
            .expect("rustls tls12 cache poisoned")
            .get(server_name)
            .cloned()
    }

    fn remove_tls12_session(&self, server_name: &ServerName<'static>) {
        self.tls12_sessions
            .lock()
            .expect("rustls tls12 cache poisoned")
            .remove(server_name);
    }

    fn insert_tls13_ticket(
        &self,
        server_name: ServerName<'static>,
        value: Tls13ClientSessionValue,
    ) {
        self.tls13_inserted.fetch_add(1, Ordering::Relaxed);
        if value.max_early_data_size() > 0 {
            self.tls13_early_inserted.fetch_add(1, Ordering::Relaxed);
        }
        let mut tickets = self
            .tls13_tickets
            .lock()
            .expect("rustls ticket cache poisoned");
        let queue = tickets.entry(server_name).or_default();
        if queue.len() == self.capacity {
            queue.pop_front();
        }
        queue.push_back(value);
    }

    fn take_tls13_ticket(
        &self,
        server_name: &ServerName<'static>,
    ) -> Option<Tls13ClientSessionValue> {
        let ticket = self
            .tls13_tickets
            .lock()
            .expect("rustls ticket cache poisoned")
            .get_mut(server_name)
            .and_then(VecDeque::pop_back);
        if let Some(value) = ticket.as_ref() {
            self.tls13_taken.fetch_add(1, Ordering::Relaxed);
            if value.max_early_data_size() > 0 {
                self.tls13_early_taken.fetch_add(1, Ordering::Relaxed);
            }
        }
        ticket
    }
}

fn init_crypto_provider() {
    RUSTLS_PROVIDER.call_once(|| {
        let _ = rustls::crypto::ring::default_provider().install_default();
    });
}

fn no_verifier() -> Arc<NoVerifier> {
    NO_VERIFIER.get_or_init(|| Arc::new(NoVerifier)).clone()
}

fn shared_client_resumption(verify: bool) -> rustls::client::Resumption {
    rustls::client::Resumption::store(shared_session_store(verify))
}

fn shared_session_store(verify: bool) -> Arc<ObservedClientSessionStore> {
    let slot = if verify {
        &RUSTLS_VERIFY_RESUMPTION
    } else {
        &RUSTLS_NO_VERIFY_RESUMPTION
    };
    slot.get_or_init(|| Arc::new(ObservedClientSessionStore::new(4096)))
        .clone()
}

fn shared_session_store_inserted(verify: bool) -> u64 {
    shared_session_store(verify).inserted()
}

fn shared_session_store_early_inserted(verify: bool) -> u64 {
    shared_session_store(verify).early_inserted()
}

fn shared_session_store_taken(verify: bool) -> u64 {
    shared_session_store(verify).taken()
}

fn shared_session_store_early_taken(verify: bool) -> u64 {
    shared_session_store(verify).early_taken()
}

fn store_error(message: impl Into<String>) -> i32 {
    let message = message.into().replace('\0', " ");
    let c_string =
        CString::new(message).unwrap_or_else(|_| CString::new("rust packet ffi error").unwrap());
    LAST_ERROR.with(|last_error| *last_error.borrow_mut() = Some(c_string));
    -1
}

fn clear_error() {
    LAST_ERROR.with(|last_error| *last_error.borrow_mut() = None);
}

fn ffi_result<T, F>(f: F) -> Result<T, i32>
where
    F: FnOnce() -> Result<T, String>,
{
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(Ok(value)) => {
            clear_error();
            Ok(value)
        }
        Ok(Err(error)) => Err(store_error(error)),
        Err(_) => Err(store_error("panic in rust packet ffi")),
    }
}

unsafe fn cstr(ptr: *const c_char) -> Result<String, String> {
    if ptr.is_null() {
        return Err("null string pointer".into());
    }
    CStr::from_ptr(ptr)
        .to_str()
        .map(|s| s.to_owned())
        .map_err(|e| e.to_string())
}

fn socket_from_qpf(addr: &QpfAddr) -> SocketAddr {
    SocketAddr::new(IpAddr::V6(Ipv6Addr::from(addr.ip)), addr.port)
}

fn qpf_from_socket(addr: SocketAddr) -> QpfAddr {
    match addr {
        SocketAddr::V6(v6) => QpfAddr {
            ip: v6.ip().octets(),
            port: v6.port(),
        },
        SocketAddr::V4(v4) => QpfAddr {
            ip: v4.ip().to_ipv6_mapped().octets(),
            port: v4.port(),
        },
    }
}

fn load_certs(path: &str) -> Result<Vec<CertificateDer<'static>>, String> {
    let file = std::fs::File::open(path).map_err(|e| format!("open cert {path}: {e}"))?;
    let mut reader = std::io::BufReader::new(file);
    rustls_pemfile::certs(&mut reader)
        .collect::<Result<Vec<_>, _>>()
        .map_err(|e| format!("parse cert {path}: {e}"))
}

fn load_key(path: &str) -> Result<PrivateKeyDer<'static>, String> {
    let file = std::fs::File::open(path).map_err(|e| format!("open key {path}: {e}"))?;
    let mut reader = std::io::BufReader::new(file);
    rustls_pemfile::private_key(&mut reader)
        .map_err(|e| format!("parse key {path}: {e}"))?
        .ok_or_else(|| format!("no private key in {path}"))
}

fn client_tls_config(
    certs: Vec<CertificateDer<'static>>,
    verify: bool,
) -> Arc<rustls::ClientConfig> {
    let key = ClientTlsConfigKey {
        verify,
        certs: certs
            .iter()
            .map(|cert| cert.as_ref().to_vec())
            .collect::<Vec<_>>(),
    };
    let cache = RUSTLS_CLIENT_CONFIGS.get_or_init(|| Mutex::new(HashMap::new()));
    if let Some(config) = cache
        .lock()
        .expect("rustls client config cache poisoned")
        .get(&key)
        .cloned()
    {
        return config;
    }

    let builder = rustls::ClientConfig::builder_with_provider(Arc::new(
        rustls::crypto::ring::default_provider(),
    ))
    .with_protocol_versions(&[&rustls::version::TLS13])
    .expect("ring provider supports TLS 1.3");

    let mut config = if verify {
        let mut roots = rustls::RootCertStore::empty();
        for cert in certs {
            roots
                .add(cert)
                .expect("benchmark root certificate is valid");
        }
        builder.with_root_certificates(roots).with_no_client_auth()
    } else {
        builder
            .dangerous()
            .with_custom_certificate_verifier(no_verifier())
            .with_no_client_auth()
    };
    config.enable_early_data = true;
    config.resumption = shared_client_resumption(verify);
    config.alpn_protocols = vec![ALPN.to_vec()];
    let config = Arc::new(config);
    cache
        .lock()
        .expect("rustls client config cache poisoned")
        .insert(key, config.clone());
    config
}

fn checked_slice<'a>(ptr: *const u8, len: usize) -> Result<&'a [u8], String> {
    if len == 0 {
        return Ok(&[]);
    }
    if ptr.is_null() && len != 0 {
        return Err("null data pointer".into());
    }
    Ok(unsafe { std::slice::from_raw_parts(ptr, len) })
}

fn checked_mut_slice<'a>(ptr: *mut u8, len: usize) -> Result<&'a mut [u8], String> {
    if len == 0 {
        return Ok(&mut []);
    }
    if ptr.is_null() && len != 0 {
        return Err("null mutable data pointer".into());
    }
    Ok(unsafe { std::slice::from_raw_parts_mut(ptr, len) })
}

macro_rules! proto_engine {
    (
        $mod_name:ident,
        $engine_name:ident,
        $proto:path,
        $bbr_expr:expr,
        $poll_datagrams:expr,
        $handle_datagram:expr
    ) => {
        mod $mod_name {
            use super::*;
            use bytes::{Bytes, BytesMut};
            use $proto as proto;

            struct ConnState {
                conn: proto::Connection,
                connected: bool,
                // Validated extra paths that were not abandoned since.
                extra_paths: BTreeSet<proto::PathId>,
                accepted_streams: VecDeque<u64>,
            }

            struct Outbound {
                destination: SocketAddr,
                bytes: Vec<u8>,
            }

            pub struct $engine_name {
                endpoint: proto::Endpoint,
                client_config: Option<proto::ClientConfig>,
                server_config: Option<Arc<proto::ServerConfig>>,
                connections: HashMap<proto::ConnectionHandle, ConnState>,
                accepted_connections: VecDeque<u64>,
                outbound: VecDeque<Outbound>,
                base_us: u64,
                base_instant: Instant,
                tls_verify_peer: bool,
                resumption_insert_baseline: u64,
                resumption_take_baseline: u64,
                resumption_early_take_baseline: u64,
            }

            impl $engine_name {
                pub fn new(config: &QpfConfig) -> Result<Self, String> {
                    init_crypto_provider();
                    let cert_path = unsafe { cstr(config.cert_path)? };
                    let chain_path = unsafe { cstr(config.chain_path)? };
                    let certs = load_certs(&cert_path)?;
                    let connection_window = config.connection_window.min(u32::MAX as u64) as u32;
                    let stream_window = config.stream_window.min(u32::MAX as u64) as u32;
                    let mut transport = proto::TransportConfig::default();
                    transport
                        .receive_window(proto::VarInt::from_u32(connection_window))
                        .stream_receive_window(proto::VarInt::from_u32(stream_window))
                        .send_window(config.connection_window)
                        .max_concurrent_bidi_streams(proto::VarInt::from_u32(
                            config.max_bidi_streams.min(u32::MAX as u64) as u32,
                        ))
                        .max_concurrent_uni_streams(proto::VarInt::from_u32(
                            config.max_uni_streams.min(u32::MAX as u64) as u32,
                        ))
                        .max_idle_timeout(Some(
                            proto::IdleTimeout::try_from(Duration::from_millis(
                                config.idle_timeout_ms,
                            ))
                            .map_err(|e| format!("{e:?}"))?,
                        ))
                        .datagram_receive_buffer_size(Some(
                            config.connection_window.min(usize::MAX as u64) as usize,
                        ))
                        .datagram_send_buffer_size(
                            config.connection_window.min(usize::MAX as u64) as usize
                        )
                        .enable_segmentation_offload(false);
                    if config.use_bbr {
                        transport.congestion_controller_factory($bbr_expr);
                    }
                    if config.max_paths > 1 {
                        transport.max_concurrent_multipath_paths(config.max_paths);
                    }
                    let transport = Arc::new(transport);

                    let mut endpoint_config = proto::EndpointConfig::default();
                    endpoint_config
                        .max_udp_payload_size(
                            config
                                .udp_payload_size
                                .try_into()
                                .map_err(|e| format!("{e:?}"))?,
                        )
                        .map_err(|e| format!("{e:?}"))?;
                    let endpoint_config = Arc::new(endpoint_config);
                    let (server_config, client_config) = if config.is_server {
                        let key_path = unsafe { cstr(config.key_path)? };
                        let key = load_key(&key_path)?;
                        let mut tls = rustls::ServerConfig::builder_with_provider(Arc::new(
                            rustls::crypto::ring::default_provider(),
                        ))
                        .with_protocol_versions(&[&rustls::version::TLS13])
                        .map_err(|e| format!("server tls versions: {e:?}"))?
                        .with_no_client_auth()
                        .with_single_cert(certs, key)
                        .map_err(|e| format!("server tls cert: {e}"))?;
                        tls.max_early_data_size = u32::MAX;
                        tls.alpn_protocols = vec![ALPN.to_vec()];
                        let quic_tls = proto::crypto::rustls::QuicServerConfig::try_from(tls)
                            .map_err(|e| format!("server quic tls config: {e:?}"))?;
                        let mut server = proto::ServerConfig::with_crypto(Arc::new(quic_tls));
                        server.transport_config(transport.clone());
                        (Some(Arc::new(server)), None)
                    } else {
                        let roots = if config.tls_verify_peer {
                            load_certs(&chain_path)?
                        } else {
                            certs
                        };
                        let tls = client_tls_config(roots, config.tls_verify_peer);
                        let quic_tls = proto::crypto::rustls::QuicClientConfig::try_from(tls)
                            .map_err(|e| format!("client tls config: {e:?}"))?;
                        let mut client = proto::ClientConfig::new(Arc::new(quic_tls));
                        client.transport_config(transport.clone());
                        (None, Some(client))
                    };

                    Ok(Self {
                        endpoint: proto::Endpoint::new(
                            endpoint_config,
                            server_config.clone(),
                            false,
                        ),
                        client_config,
                        server_config,
                        connections: HashMap::new(),
                        accepted_connections: VecDeque::new(),
                        outbound: VecDeque::new(),
                        base_us: config.now_us,
                        base_instant: Instant::now(),
                        tls_verify_peer: config.tls_verify_peer,
                        resumption_insert_baseline: 0,
                        resumption_take_baseline: 0,
                        resumption_early_take_baseline: 0,
                    })
                }

                fn now(&self, now_us: u64) -> Instant {
                    let delta = now_us.saturating_sub(self.base_us);
                    self.base_instant + Duration::from_micros(delta)
                }

                fn stream_id(raw: u64) -> proto::StreamId {
                    proto::StreamId::new(
                        if raw & 1 == 0 {
                            proto::Side::Client
                        } else {
                            proto::Side::Server
                        },
                        if raw & 2 == 0 {
                            proto::Dir::Bi
                        } else {
                            proto::Dir::Uni
                        },
                        raw >> 2,
                    )
                }

                fn queue_transmit(&mut self, transmit: proto::Transmit, buf: &[u8]) {
                    if let Some(segment_size) = transmit.segment_size {
                        for chunk in buf.chunks(segment_size) {
                            self.outbound.push_back(Outbound {
                                destination: transmit.destination,
                                bytes: chunk.to_vec(),
                            });
                        }
                    } else {
                        self.outbound.push_back(Outbound {
                            destination: transmit.destination,
                            bytes: buf.to_vec(),
                        });
                    }
                }

                // `buf` holds what Endpoint::handle wrote for this datagram: a
                // DatagramEvent::Response (version negotiation, stateless reset,
                // retry) is sent from it.
                fn process_datagram_event(
                    &mut self,
                    event: proto::DatagramEvent,
                    now: Instant,
                    buf: &mut Vec<u8>,
                ) -> Result<(), String> {
                    match event {
                        proto::DatagramEvent::NewConnection(incoming) => {
                            let (ch, conn) = self
                                .endpoint
                                .accept(incoming, now, buf, self.server_config.clone())
                                .map_err(|e| format!("accept: {:?}", e.cause))?;
                            self.connections.insert(
                                ch,
                                ConnState {
                                    conn,
                                    connected: false,
                                    extra_paths: BTreeSet::new(),
                                    accepted_streams: VecDeque::new(),
                                },
                            );
                            self.accepted_connections.push_back(ch.0 as u64);
                        }
                        proto::DatagramEvent::ConnectionEvent(ch, event) => {
                            if let Some(state) = self.connections.get_mut(&ch) {
                                state.conn.handle_event(event);
                            }
                        }
                        proto::DatagramEvent::Response(transmit) => {
                            let size = transmit.size;
                            self.queue_transmit(transmit, &buf[..size]);
                        }
                    }
                    Ok(())
                }

                fn drive(&mut self, now_us: u64) -> Result<(), String> {
                    let now = self.now(now_us);
                    for state in self.connections.values_mut() {
                        if state
                            .conn
                            .poll_timeout()
                            .is_some_and(|deadline| deadline <= now)
                        {
                            state.conn.handle_timeout(now);
                        }
                    }

                    for _ in 0..MAX_PROTO_DRIVE_PASSES {
                        let mut endpoint_events = Vec::new();
                        let mut transmits = Vec::new();
                        let mut app_events = Vec::new();

                        for (ch, state) in self.connections.iter_mut() {
                            while let Some(event) = state.conn.poll_endpoint_events() {
                                endpoint_events.push((*ch, event));
                            }
                            while let Some(event) = state.conn.poll() {
                                app_events.push((*ch, event));
                            }
                            let mut buf = Vec::with_capacity(usize::from(
                                self.endpoint.config().get_max_udp_payload_size() as usize,
                            ));
                            while let Some(transmit) =
                                state.conn.poll_transmit(now, $poll_datagrams, &mut buf)
                            {
                                let size = transmit.size;
                                transmits.push((transmit, buf[..size].to_vec()));
                                buf.clear();
                            }
                        }

                        let mut had_progress = !endpoint_events.is_empty() || !transmits.is_empty();

                        for (ch, event) in endpoint_events {
                            if let Some(event) = self.endpoint.handle_event(ch, event) {
                                if let Some(state) = self.connections.get_mut(&ch) {
                                    state.conn.handle_event(event);
                                }
                            }
                        }

                        let is_client = self.client_config.is_some();
                        let mut lost = None;
                        for (ch, event) in app_events {
                            if let Some(state) = self.connections.get_mut(&ch) {
                                #[allow(unreachable_patterns)]
                                match event {
                                    proto::Event::Connected => {
                                        state.connected = true;
                                        had_progress = true;
                                    }
                                    proto::Event::Path(proto::PathEvent::Established { id, .. })
                                        if id != proto::PathId::ZERO =>
                                    {
                                        state.extra_paths.insert(id);
                                        had_progress = true;
                                    }
                                    proto::Event::Path(proto::PathEvent::Abandoned { id, .. }) => {
                                        state.extra_paths.remove(&id);
                                        had_progress = true;
                                    }
                                    // A client never expects to lose its connection.
                                    // A server sees clients leave or go silent; only
                                    // a loss it detected itself is a failure.
                                    proto::Event::ConnectionLost { reason } => {
                                        let peer_left = matches!(
                                            reason,
                                            proto::ConnectionError::ConnectionClosed(_)
                                                | proto::ConnectionError::ApplicationClosed(_)
                                                | proto::ConnectionError::Reset
                                                | proto::ConnectionError::TimedOut
                                        );
                                        if is_client || !peer_left {
                                            lost = Some(format!(
                                                "connection lost: {reason}"
                                            ));
                                        }
                                        had_progress = true;
                                    }
                                    proto::Event::Stream(proto::StreamEvent::Opened { dir })
                                        if dir == proto::Dir::Bi =>
                                    {
                                        let before = state.accepted_streams.len();
                                        while let Some(stream_id) =
                                            state.conn.streams().accept(proto::Dir::Bi)
                                        {
                                            state.accepted_streams.push_back(u64::from(stream_id));
                                        }
                                        if state.accepted_streams.len() != before {
                                            had_progress = true;
                                        }
                                    }
                                    proto::Event::Stream(proto::StreamEvent::Opened { .. })
                                    | proto::Event::Stream(proto::StreamEvent::Readable {
                                        ..
                                    })
                                    | proto::Event::Stream(proto::StreamEvent::Writable {
                                        ..
                                    })
                                    | proto::Event::Stream(proto::StreamEvent::Finished {
                                        ..
                                    })
                                    | proto::Event::Stream(proto::StreamEvent::Stopped {
                                        ..
                                    })
                                    | proto::Event::Stream(proto::StreamEvent::Available {
                                        ..
                                    })
                                    | proto::Event::HandshakeDataReady
                                    | proto::Event::HandshakeConfirmed
                                    | proto::Event::DatagramReceived
                                    | proto::Event::DatagramsUnblocked => {}
                                    _ => {}
                                }
                            }
                        }

                        for (transmit, bytes) in transmits {
                            self.queue_transmit(transmit, &bytes);
                        }
                        if let Some(error) = lost {
                            return Err(error);
                        }

                        if !had_progress || !self.outbound.is_empty() {
                            break;
                        }
                    }
                    Ok(())
                }
            }

            impl PacketEngine for $engine_name {
                fn connect(&mut self, remote: SocketAddr, now_us: u64) -> Result<u64, String> {
                    let now = self.now(now_us);
                    let config = self
                        .client_config
                        .clone()
                        .ok_or_else(|| "connect called on server endpoint".to_string())?;
                    // Tickets counted after this point come from this connection.
                    self.resumption_insert_baseline =
                        shared_session_store_inserted(self.tls_verify_peer);
                    let (ch, conn) = self
                        .endpoint
                        .connect(now, config, remote, "localhost")
                        .map_err(|e| format!("connect: {e:?}"))?;
                    if std::env::var_os("QUICPERF_PACKET_RESUMPTION_DEBUG").is_some() {
                        let early_crypto = conn.crypto_session().early_crypto().is_some();
                        let transport_parameters = conn.crypto_session().transport_parameters();
                        eprintln!(
                            "{} connect conn={} has_0rtt={} early_crypto={} transport_parameters={:?} taken={} early_taken={}",
                            stringify!($engine_name),
                            ch.0,
                            conn.has_0rtt(),
                            early_crypto,
                            transport_parameters,
                            shared_session_store_taken(self.tls_verify_peer),
                            shared_session_store_early_taken(self.tls_verify_peer)
                        );
                    }
                    self.connections.insert(
                        ch,
                        ConnState {
                            conn,
                            connected: false,
                            extra_paths: BTreeSet::new(),
                            accepted_streams: VecDeque::new(),
                        },
                    );
                    Ok(ch.0 as u64)
                }

                fn accept_connection(&mut self) -> Option<u64> {
                    self.accepted_connections.pop_front()
                }

                fn is_connected(&mut self, conn_id: u64, now_us: u64) -> Result<bool, String> {
                    self.drive(now_us)?;
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    Ok(self
                        .connections
                        .get(&ch)
                        .is_some_and(|state| state.connected))
                }

                fn receive(
                    &mut self,
                    remote: SocketAddr,
                    data: &[u8],
                    now_us: u64,
                ) -> Result<(), String> {
                    let now = self.now(now_us);
                    let mut buf = Vec::with_capacity(usize::from(
                        self.endpoint.config().get_max_udp_payload_size() as usize,
                    ));
                    if let Some(event) = ($handle_datagram)(
                        &mut self.endpoint,
                        now,
                        remote,
                        BytesMut::from(data),
                        &mut buf,
                    ) {
                        self.process_datagram_event(event, now, &mut buf)?;
                    }
                    self.drive(now_us)
                }

                fn poll_transmit(
                    &mut self,
                    now_us: u64,
                    out: &mut [u8],
                ) -> Result<Option<(SocketAddr, usize)>, String> {
                    self.drive(now_us)?;
                    if let Some(next) = self.outbound.pop_front() {
                        if next.bytes.len() > out.len() {
                            return Err("transmit buffer too small".into());
                        }
                        out[..next.bytes.len()].copy_from_slice(&next.bytes);
                        Ok(Some((next.destination, next.bytes.len())))
                    } else {
                        Ok(None)
                    }
                }

                fn next_timeout_us(&mut self, now_us: u64) -> Result<Option<u64>, String> {
                    let now = self.now(now_us);
                    let timeout = self
                        .connections
                        .values_mut()
                        .filter_map(|state| state.conn.poll_timeout())
                        .min();
                    Ok(timeout.map(|deadline| {
                        if deadline <= now {
                            0
                        } else {
                            deadline
                                .duration_since(now)
                                .as_micros()
                                .min(u64::MAX as u128) as u64
                        }
                    }))
                }

                fn on_timeout(&mut self, now_us: u64) -> Result<(), String> {
                    self.drive(now_us)
                }

                fn export_resumption_state(
                    &mut self,
                    _conn_id: u64,
                    now_us: u64,
                    _out: &mut Vec<u8>,
                ) -> Result<bool, String> {
                    self.drive(now_us)?;
                    if std::env::var_os("QUICPERF_PACKET_RESUMPTION_DEBUG").is_some() {
                        eprintln!(
                            "{} resumption export inserted={} early_inserted={} taken={} early_taken={}",
                            stringify!($engine_name),
                            shared_session_store_inserted(self.tls_verify_peer),
                            shared_session_store_early_inserted(self.tls_verify_peer),
                            shared_session_store_taken(self.tls_verify_peer),
                            shared_session_store_early_taken(self.tls_verify_peer)
                        );
                    }
                    Ok(shared_session_store_inserted(self.tls_verify_peer)
                        > self.resumption_insert_baseline)
                }

                fn import_resumption_state(
                    &mut self,
                    _data: &[u8],
                    _use_zero_rtt: bool,
                    _now_us: u64,
                ) -> Result<bool, String> {
                    self.resumption_take_baseline =
                        shared_session_store_taken(self.tls_verify_peer);
                    self.resumption_early_take_baseline =
                        shared_session_store_early_taken(self.tls_verify_peer);
                    if std::env::var_os("QUICPERF_PACKET_RESUMPTION_DEBUG").is_some() {
                        eprintln!(
                            "{} resumption import inserted={} early_inserted={} taken={} early_taken={}",
                            stringify!($engine_name),
                            shared_session_store_inserted(self.tls_verify_peer),
                            shared_session_store_early_inserted(self.tls_verify_peer),
                            self.resumption_take_baseline,
                            self.resumption_early_take_baseline
                        );
                    }
                    Ok(shared_session_store_inserted(self.tls_verify_peer) > 0)
                }

                fn connection_resumed(
                    &mut self,
                    conn_id: u64,
                    now_us: u64,
                ) -> Result<bool, String> {
                    self.drive(now_us)?;
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let state = self
                        .connections
                        .get(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    if std::env::var_os("QUICPERF_PACKET_RESUMPTION_DEBUG").is_some() {
                        eprintln!(
                            "{} connection_resumed conn={} connected={} has_0rtt={} accepted_0rtt={} taken={} early_taken={} baseline={} early_baseline={}",
                            stringify!($engine_name),
                            conn_id,
                            state.connected,
                            state.conn.has_0rtt(),
                            state.conn.accepted_0rtt(),
                            shared_session_store_taken(self.tls_verify_peer),
                            shared_session_store_early_taken(self.tls_verify_peer),
                            self.resumption_take_baseline,
                            self.resumption_early_take_baseline
                        );
                    }
                    Ok(state.connected
                        && (shared_session_store_taken(self.tls_verify_peer)
                            > self.resumption_take_baseline
                            || state.conn.accepted_0rtt()
                            || (state.conn.has_0rtt()
                                && shared_session_store_early_taken(self.tls_verify_peer)
                                    > self.resumption_early_take_baseline)))
                }

                fn zero_rtt_attempted(
                    &mut self,
                    conn_id: u64,
                    now_us: u64,
                ) -> Result<bool, String> {
                    self.drive(now_us)?;
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let state = self
                        .connections
                        .get(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    if std::env::var_os("QUICPERF_PACKET_RESUMPTION_DEBUG").is_some() {
                        eprintln!(
                            "{} zero_rtt_attempted conn={} connected={} has_0rtt={} accepted_0rtt={} taken={} early_taken={} baseline={} early_baseline={}",
                            stringify!($engine_name),
                            conn_id,
                            state.connected,
                            state.conn.has_0rtt(),
                            state.conn.accepted_0rtt(),
                            shared_session_store_taken(self.tls_verify_peer),
                            shared_session_store_early_taken(self.tls_verify_peer),
                            self.resumption_take_baseline,
                            self.resumption_early_take_baseline
                        );
                    }
                    Ok(state.conn.has_0rtt())
                }

                fn zero_rtt_accepted(&mut self, conn_id: u64, now_us: u64) -> Result<bool, String> {
                    self.drive(now_us)?;
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let state = self
                        .connections
                        .get(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    Ok(state.conn.accepted_0rtt())
                }

                fn open_path(
                    &mut self,
                    conn_id: u64,
                    remote: SocketAddr,
                    now_us: u64,
                ) -> Result<bool, String> {
                    self.drive(now_us)?;
                    let now = self.now(now_us);
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let state = self
                        .connections
                        .get_mut(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    // noq tells paths apart by remote address and local IP: each
                    // path needs its own remote address when the local IP is shared.
                    match state.conn.open_path(
                        proto::FourTuple::from_remote(remote),
                        proto::PathStatus::Available,
                        now,
                    ) {
                        Ok(_) => Ok(true),
                        Err(proto::PathError::RemoteCidsExhausted)
                        | Err(proto::PathError::MaxPathIdReached) => Ok(false),
                        Err(error) => Err(format!("open_path: {error:?}")),
                    }
                }

                fn extra_paths(
                    &mut self,
                    conn_id: u64,
                    now_us: u64,
                ) -> Result<Option<u64>, String> {
                    self.drive(now_us)?;
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let state = self
                        .connections
                        .get(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    Ok(state
                        .conn
                        .is_multipath_negotiated()
                        .then_some(state.extra_paths.len() as u64))
                }

                fn zero_rtt_rejected(&mut self, conn_id: u64, now_us: u64) -> Result<bool, String> {
                    self.drive(now_us)?;
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let state = self
                        .connections
                        .get(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    Ok(state.connected && state.conn.has_0rtt() && !state.conn.accepted_0rtt())
                }

                fn open_bidi(&mut self, conn_id: u64, now_us: u64) -> Result<Option<u64>, String> {
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let state = self
                        .connections
                        .get_mut(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    let stream_id = state.conn.streams().open(proto::Dir::Bi).map(u64::from);
                    self.drive(now_us)?;
                    Ok(stream_id)
                }

                fn accept_bidi(
                    &mut self,
                    conn_id: u64,
                    now_us: u64,
                ) -> Result<Option<u64>, String> {
                    self.drive(now_us)?;
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let state = self
                        .connections
                        .get_mut(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    if state.accepted_streams.is_empty() {
                        while let Some(stream_id) = state.conn.streams().accept(proto::Dir::Bi) {
                            state.accepted_streams.push_back(u64::from(stream_id));
                        }
                    }
                    Ok(state.accepted_streams.pop_front())
                }

                fn stream_send(
                    &mut self,
                    conn_id: u64,
                    stream_id: u64,
                    data: &[u8],
                    now_us: u64,
                ) -> Result<usize, String> {
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let sid = Self::stream_id(stream_id);
                    let state = self
                        .connections
                        .get_mut(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    let written = match state.conn.send_stream(sid).write(data) {
                        Ok(written) => written,
                        Err(proto::WriteError::Blocked) => 0,
                        Err(error) => return Err(format!("stream_send: {error:?}")),
                    };
                    self.drive(now_us)?;
                    Ok(written)
                }

                fn stream_recv(
                    &mut self,
                    conn_id: u64,
                    stream_id: u64,
                    out: &mut [u8],
                    now_us: u64,
                ) -> Result<(usize, bool), String> {
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let sid = Self::stream_id(stream_id);
                    let state = self
                        .connections
                        .get_mut(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    // Fill `out` from as many received chunks as are ready. A
                    // fin or error after some data is reported by the next call.
                    let result = match state.conn.recv_stream(sid).read(true) {
                        Ok(mut chunks) => {
                            let mut len = 0;
                            let mut result = Ok((0, false));
                            while len < out.len() {
                                match chunks.next(out.len() - len) {
                                    Ok(Some(chunk)) => {
                                        out[len..len + chunk.bytes.len()].copy_from_slice(&chunk.bytes);
                                        len += chunk.bytes.len();
                                        result = Ok((len, false));
                                    }
                                    Ok(None) => {
                                        if len == 0 {
                                            result = Ok((0, true));
                                        }
                                        break;
                                    }
                                    Err(proto::ReadError::Blocked) => break,
                                    Err(error) => {
                                        if len == 0 {
                                            result = Err(format!("stream_recv: {error:?}"));
                                        }
                                        break;
                                    }
                                }
                            }
                            let _ = chunks.finalize();
                            result
                        }
                        Err(proto::ReadableError::ClosedStream) => Ok((0, true)),
                        Err(error) => Err(format!("stream_recv: {error:?}")),
                    }?;
                    self.drive(now_us)?;
                    Ok(result)
                }

                fn stream_finish(
                    &mut self,
                    conn_id: u64,
                    stream_id: u64,
                    now_us: u64,
                ) -> Result<(), String> {
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let sid = Self::stream_id(stream_id);
                    let state = self
                        .connections
                        .get_mut(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    match state.conn.send_stream(sid).finish() {
                        Ok(()) | Err(proto::FinishError::Stopped(_)) => {}
                        Err(error) => return Err(format!("stream_finish: {error:?}")),
                    }
                    self.drive(now_us)
                }

                fn datagram_send(
                    &mut self,
                    conn_id: u64,
                    data: &[u8],
                    _now_us: u64,
                ) -> Result<bool, String> {
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let state = self
                        .connections
                        .get_mut(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    let sent = match state
                        .conn
                        .datagrams()
                        .send(Bytes::copy_from_slice(data), false)
                    {
                        Ok(()) => true,
                        Err(proto::SendDatagramError::Blocked(_)) => false,
                        Err(error) => return Err(format!("datagram_send: {error:?}")),
                    };
                    Ok(sent)
                }

                fn datagram_recv(
                    &mut self,
                    conn_id: u64,
                    out: &mut [u8],
                    _now_us: u64,
                ) -> Result<Option<usize>, String> {
                    let ch = proto::ConnectionHandle(conn_id as usize);
                    let state = self
                        .connections
                        .get_mut(&ch)
                        .ok_or_else(|| format!("unknown connection {conn_id}"))?;
                    let Some(datagram) = state.conn.datagrams().recv() else {
                        return Ok(None);
                    };
                    if datagram.len() > out.len() {
                        return Err(format!(
                            "datagram_recv buffer too small: {} > {}",
                            datagram.len(),
                            out.len()
                        ));
                    }
                    let len = datagram.len();
                    out[..len].copy_from_slice(&datagram);
                    Ok(Some(len))
                }
            }
        }
    };
}

proto_engine!(
    noq_engine,
    NoqEngine,
    noq_proto,
    Arc::new(noq_proto::congestion::Bbr3Config::default()),
    std::num::NonZeroUsize::new(MAX_DATAGRAMS).unwrap(),
    |endpoint: &mut noq_proto::Endpoint, now, remote, data, buf: &mut Vec<u8>| endpoint.handle(
        now,
        noq_proto::FourTuple::from_remote(remote),
        None,
        data,
        buf
    )
);

#[no_mangle]
pub extern "C" fn qpf_engine_new(config: *const QpfConfig) -> *mut qpf_engine_t {
    match ffi_result(|| {
        let config = unsafe { config.as_ref() }.ok_or_else(|| "null config".to_string())?;
        let engine = match config.library {
            QPF_LIBRARY_NOQ => Engine::Noq(noq_engine::NoqEngine::new(config)?),
            other => return Err(format!("unknown rust packet library {other}")),
        };
        Ok(Box::into_raw(Box::new(qpf_engine_t { engine })))
    }) {
        Ok(engine) => engine,
        Err(_) => ptr::null_mut(),
    }
}

#[no_mangle]
pub extern "C" fn qpf_engine_free(engine: *mut qpf_engine_t) {
    if !engine.is_null() {
        unsafe {
            drop(Box::from_raw(engine));
        }
    }
}

fn engine_mut<'a>(engine: *mut qpf_engine_t) -> Result<&'a mut qpf_engine_t, String> {
    unsafe { engine.as_mut() }.ok_or_else(|| "null engine".to_string())
}

#[no_mangle]
pub extern "C" fn qpf_engine_connect(
    engine: *mut qpf_engine_t,
    remote: *const QpfAddr,
    now_us: u64,
    conn_id: *mut u64,
) -> i32 {
    ffi_result(|| {
        let engine = engine_mut(engine)?;
        let remote = unsafe { remote.as_ref() }.ok_or_else(|| "null remote".to_string())?;
        let conn = engine.engine.connect(socket_from_qpf(remote), now_us)?;
        unsafe { *conn_id = conn };
        Ok(())
    })
    .map(|_| 0)
    .unwrap_or_else(|status| status)
}

#[no_mangle]
pub extern "C" fn qpf_engine_accept_connection(
    engine: *mut qpf_engine_t,
    conn_id: *mut u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        if let Some(conn) = engine.engine.accept_connection() {
            unsafe { *conn_id = conn };
            Ok(1)
        } else {
            Ok(0)
        }
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_engine_is_connected(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        engine
            .engine
            .is_connected(conn_id, now_us)
            .map(|v| if v { 1 } else { 0 })
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_engine_receive(
    engine: *mut qpf_engine_t,
    remote: *const QpfAddr,
    data: *const u8,
    len: usize,
    now_us: u64,
) -> i32 {
    ffi_result(|| {
        let engine = engine_mut(engine)?;
        let remote = unsafe { remote.as_ref() }.ok_or_else(|| "null remote".to_string())?;
        let data = checked_slice(data, len)?;
        engine.engine.receive(socket_from_qpf(remote), data, now_us)
    })
    .map(|_| 0)
    .unwrap_or_else(|status| status)
}

#[no_mangle]
pub extern "C" fn qpf_engine_poll_transmit(
    engine: *mut qpf_engine_t,
    remote: *mut QpfAddr,
    data: *mut u8,
    capacity: usize,
    len: *mut usize,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        let out = checked_mut_slice(data, capacity)?;
        match engine.engine.poll_transmit(now_us, out)? {
            Some((destination, written)) => {
                unsafe {
                    *remote = qpf_from_socket(destination);
                    *len = written;
                }
                Ok(1)
            }
            None => Ok(0),
        }
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_engine_next_timeout_us(
    engine: *mut qpf_engine_t,
    now_us: u64,
    timeout_us: *mut u64,
) -> i32 {
    ffi_result(|| {
        let engine = engine_mut(engine)?;
        let timeout = engine.engine.next_timeout_us(now_us)?.unwrap_or(u64::MAX);
        unsafe { *timeout_us = timeout };
        Ok(())
    })
    .map(|_| 0)
    .unwrap_or_else(|status| status)
}

#[no_mangle]
pub extern "C" fn qpf_engine_on_timeout(engine: *mut qpf_engine_t, now_us: u64) -> i32 {
    ffi_result(|| {
        let engine = engine_mut(engine)?;
        engine.engine.on_timeout(now_us)
    })
    .map(|_| 0)
    .unwrap_or_else(|status| status)
}

#[no_mangle]
pub extern "C" fn qpf_engine_export_resumption_state(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    data: *mut u8,
    capacity: usize,
    len: *mut usize,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        if len.is_null() {
            return Err("null resumption length pointer".to_string());
        }
        let mut state = Vec::new();
        let exported = engine
            .engine
            .export_resumption_state(conn_id, now_us, &mut state)?;
        if !exported {
            unsafe { *len = 0 };
            return Ok(0);
        }
        if state.len() > capacity {
            return Err(format!(
                "resumption state buffer too small: {} > {}",
                state.len(),
                capacity
            ));
        }
        let out = checked_mut_slice(data, capacity)?;
        out[..state.len()].copy_from_slice(&state);
        unsafe { *len = state.len() };
        Ok(1)
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_engine_import_resumption_state(
    engine: *mut qpf_engine_t,
    data: *const u8,
    len: usize,
    use_zero_rtt: bool,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        let data = checked_slice(data, len)?;
        engine
            .engine
            .import_resumption_state(data, use_zero_rtt, now_us)
            .map(|imported| if imported { 1 } else { 0 })
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_connection_resumed(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        engine
            .engine
            .connection_resumed(conn_id, now_us)
            .map(|value| if value { 1 } else { 0 })
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_connection_zero_rtt_attempted(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        engine
            .engine
            .zero_rtt_attempted(conn_id, now_us)
            .map(|value| if value { 1 } else { 0 })
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_connection_zero_rtt_accepted(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        engine
            .engine
            .zero_rtt_accepted(conn_id, now_us)
            .map(|value| if value { 1 } else { 0 })
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_connection_zero_rtt_rejected(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        engine
            .engine
            .zero_rtt_rejected(conn_id, now_us)
            .map(|value| if value { 1 } else { 0 })
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

/// 1: the path is opening; 0: not possible yet, call again; negative: error.
#[no_mangle]
pub extern "C" fn qpf_connection_open_path(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    remote: *const QpfAddr,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        let remote = unsafe { remote.as_ref() }.ok_or_else(|| "null remote".to_string())?;
        engine
            .engine
            .open_path(conn_id, socket_from_qpf(remote), now_us)
            .map(|opened| if opened { 1 } else { 0 })
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

/// 1: multipath was negotiated and `count` holds the number of paths
/// validated after the first one and not abandoned since; 0: not negotiated;
/// negative: error.
#[no_mangle]
pub extern "C" fn qpf_connection_extra_paths(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    count: *mut u64,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        Ok(match engine.engine.extra_paths(conn_id, now_us)? {
            Some(paths) => {
                unsafe { *count = paths };
                1
            }
            None => 0,
        })
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_connection_open_bidi(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    stream_id: *mut u64,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        match engine.engine.open_bidi(conn_id, now_us)? {
            Some(stream) => {
                unsafe { *stream_id = stream };
                Ok(1)
            }
            None => Ok(0),
        }
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_connection_accept_bidi(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    stream_id: *mut u64,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        match engine.engine.accept_bidi(conn_id, now_us)? {
            Some(stream) => {
                unsafe { *stream_id = stream };
                Ok(1)
            }
            None => Ok(0),
        }
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_stream_send(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    stream_id: u64,
    data: *const u8,
    len: usize,
    written: *mut usize,
    now_us: u64,
) -> i32 {
    ffi_result(|| {
        let engine = engine_mut(engine)?;
        let data = checked_slice(data, len)?;
        let count = engine
            .engine
            .stream_send(conn_id, stream_id, data, now_us)?;
        unsafe { *written = count };
        Ok(())
    })
    .map(|_| 0)
    .unwrap_or_else(|status| status)
}

#[no_mangle]
pub extern "C" fn qpf_stream_recv(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    stream_id: u64,
    data: *mut u8,
    capacity: usize,
    read: *mut usize,
    fin: *mut bool,
    now_us: u64,
) -> i32 {
    ffi_result(|| {
        let engine = engine_mut(engine)?;
        let out = checked_mut_slice(data, capacity)?;
        let (count, done) = engine.engine.stream_recv(conn_id, stream_id, out, now_us)?;
        unsafe {
            *read = count;
            *fin = done;
        }
        Ok(())
    })
    .map(|_| 0)
    .unwrap_or_else(|status| status)
}

#[no_mangle]
pub extern "C" fn qpf_stream_finish(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    stream_id: u64,
    now_us: u64,
) -> i32 {
    ffi_result(|| {
        let engine = engine_mut(engine)?;
        engine.engine.stream_finish(conn_id, stream_id, now_us)
    })
    .map(|_| 0)
    .unwrap_or_else(|status| status)
}

#[no_mangle]
pub extern "C" fn qpf_datagram_send(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    data: *const u8,
    len: usize,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        let data = checked_slice(data, len)?;
        engine.engine.datagram_send(conn_id, data, now_us)
    }) {
        Ok(sent) => {
            if sent {
                1
            } else {
                0
            }
        }
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_datagram_recv(
    engine: *mut qpf_engine_t,
    conn_id: u64,
    data: *mut u8,
    capacity: usize,
    read: *mut usize,
    now_us: u64,
) -> i32 {
    match ffi_result(|| {
        let engine = engine_mut(engine)?;
        let out = checked_mut_slice(data, capacity)?;
        match engine.engine.datagram_recv(conn_id, out, now_us)? {
            Some(count) => {
                unsafe { *read = count };
                Ok(1)
            }
            None => Ok(0),
        }
    }) {
        Ok(value) => value,
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn qpf_last_error() -> *const c_char {
    LAST_ERROR.with(|last_error| {
        last_error
            .borrow()
            .as_ref()
            .map_or(ptr::null(), |message| message.as_ptr())
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    // A server answers an Initial-sized packet of an unknown QUIC version with
    // Version Negotiation, sent from the buffer Endpoint::handle wrote.
    // A client connection that the peer never answers times out, and the
    // engine reports the loss instead of staying "not connected" for ever.
    #[test]
    fn client_reports_a_lost_connection() {
        let tls = concat!(env!("CARGO_MANIFEST_DIR"), "/../tls");
        let cert = CString::new(format!("{tls}/bench.cert.pem")).unwrap();
        let key = CString::new(format!("{tls}/bench.key.pem")).unwrap();
        let chain = CString::new(format!("{tls}/bench.chain.pem")).unwrap();
        let config = QpfConfig {
            library: QPF_LIBRARY_NOQ,
            is_server: false,
            local_addr: qpf_from_socket("[::1]:5001".parse().unwrap()),
            cert_path: cert.as_ptr(),
            key_path: key.as_ptr(),
            chain_path: chain.as_ptr(),
            tls_verify_peer: false,
            use_bbr: false,
            connection_window: 1 << 20,
            stream_window: 1 << 20,
            max_bidi_streams: 1,
            max_uni_streams: 0,
            idle_timeout_ms: 1000,
            udp_payload_size: 1452,
            now_us: 1,
            max_paths: 1,
        };
        let mut engine = noq_engine::NoqEngine::new(&config).expect("client engine");
        let conn = engine
            .connect("[::1]:4433".parse().unwrap(), 2)
            .expect("connect");

        let mut out = [0u8; 1500];
        let mut lost = None;
        for step in 1..=50u64 {
            let now_us = step * 100_000; // 5 s in all, with a 1 s idle timeout
            let result = (|| {
                while engine.poll_transmit(now_us, &mut out)?.is_some() {}
                engine.on_timeout(now_us)?;
                engine.is_connected(conn, now_us)
            })();
            if let Err(error) = result {
                lost = Some(error);
                break;
            }
        }
        let error = lost.expect("the engine reports the lost connection");
        assert!(error.contains("connection lost"), "{error}");
    }

    #[test]
    fn server_answers_unknown_version_with_version_negotiation() {
        let tls = concat!(env!("CARGO_MANIFEST_DIR"), "/../tls");
        let cert = CString::new(format!("{tls}/bench.cert.pem")).unwrap();
        let key = CString::new(format!("{tls}/bench.key.pem")).unwrap();
        let chain = CString::new(format!("{tls}/bench.chain.pem")).unwrap();
        let config = QpfConfig {
            library: QPF_LIBRARY_NOQ,
            is_server: true,
            local_addr: qpf_from_socket("[::1]:4433".parse().unwrap()),
            cert_path: cert.as_ptr(),
            key_path: key.as_ptr(),
            chain_path: chain.as_ptr(),
            tls_verify_peer: false,
            use_bbr: false,
            connection_window: 1 << 20,
            stream_window: 1 << 20,
            max_bidi_streams: 1,
            max_uni_streams: 0,
            idle_timeout_ms: 1000,
            udp_payload_size: 1452,
            now_us: 1,
            max_paths: 1,
        };
        let mut engine = noq_engine::NoqEngine::new(&config).expect("server engine");

        // Long header, unknown version 0x1a2a3a4a, 8-byte DCID and SCID, padded to 1200 bytes.
        let mut packet = vec![0u8; 1200];
        packet[0] = 0xc0;
        packet[1..5].copy_from_slice(&0x1a2a_3a4a_u32.to_be_bytes());
        packet[5] = 8;
        packet[6..14].copy_from_slice(&[1; 8]);
        packet[14] = 8;
        packet[15..23].copy_from_slice(&[2; 8]);
        engine
            .receive("[::1]:5000".parse().unwrap(), &packet, 2)
            .expect("receive");

        let mut out = [0u8; 1500];
        let (destination, len) = engine
            .poll_transmit(3, &mut out)
            .expect("poll_transmit")
            .expect("a Version Negotiation packet");
        assert_eq!(destination, "[::1]:5000".parse::<SocketAddr>().unwrap());
        assert!(len > 7);
        assert_eq!(&out[1..5], &[0, 0, 0, 0], "version field of Version Negotiation is 0");
    }
}
