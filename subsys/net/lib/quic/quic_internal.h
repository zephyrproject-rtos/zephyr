/** @file
 * @brief QUIC private header
 *
 *  This is not to be included by the application.
 */

/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/smf.h>
#include <zephyr/net/dplpmtud.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/quic.h>

#if !defined(MBEDTLS_ALLOW_PRIVATE_ACCESS)
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#endif

#if defined(CONFIG_MBEDTLS)
#include <mbedtls/net_sockets.h>
#include <mbedtls/x509.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/ssl.h>
#include <mbedtls/ssl_cookie.h>
#include <mbedtls/error.h>
#include <mbedtls/platform.h>
#include <mbedtls/ssl_cache.h>
#endif /* CONFIG_MBEDTLS */

#if defined(CONFIG_QUIC_TLS_MAX_APP_PROTOCOLS)
#define ALPN_MAX_PROTOCOLS CONFIG_QUIC_TLS_MAX_APP_PROTOCOLS
#else
#define ALPN_MAX_PROTOCOLS 0
#endif /* CONFIG_QUIC_TLS_MAX_APP_PROTOCOLS */

/* Maximum client SNI hostname (RFC 6066 server_name), including NUL. */
#define QUIC_TLS_MAX_HOSTNAME_LEN 128

#define MAX_CONN_ID_LEN 20
#define MAX_MY_CONN_ID_LEN 8

#define QUIC_VERSION_NEGOTIATION 0x00000000
#define QUIC_VERSION_1 0x00000001
#define QUIC_INITIAL_DCID_MIN_LEN 8

#define QUIC_STREAM_ID_UNASSIGNED UINT64_MAX

/**
 * Description of external buffers for payload and receiving
 */
struct quic_buffer {
	/* external buffer */
	uint8_t *buf;
	/* size of external buffer */
	size_t size;
	/* data length in external buffer */
	size_t count;
};

#define QUIC_HP_SAMPLE_LEN 16
#define QUIC_HP_MASK_LEN 5
#define QUIC_HP_MAX_PN_LEN 4

#define QUIC_HASH_SHA2_384_LEN 48
#define QUIC_HASH_SHA2_256_LEN 32
#define QUIC_HASH_SHA2_128_LEN 16
#define QUIC_HASH_CHACHA20_LEN 32

#define QUIC_HASH_MAX_LEN QUIC_HASH_SHA2_384_LEN

#define QUIC_AEAD_TAG_LEN 16
#define QUIC_RESET_TOKEN_LEN 16

/* Packet protection levels a CONNECTION_CLOSE is sent at: 1-RTT, Handshake
 * and Initial
 */
#define QUIC_CLOSE_LEVELS_MAX 3

/* Largest value a variable-length integer holds (RFC 9000 ch. 16) */
#define QUIC_VARINT_MAX ((1ULL << 62) - 1)

#define MAX_QUIC_MIN_INITIAL_SIZE 1200
#define MAX_QUIC_FRAME_SIZE 1300

/* Maximum QUIC long header size:
 * 1 (first byte) + 4 (version) + 1 (DCID len) + 20 (DCID) +
 * 1 (SCID len) + 20 (SCID) + 8 (token len varint) + 8 (length varint) +
 * 4 (packet number) = 67 bytes
 *
 * Round up to 128 for safety with tokens.
 */
#define MAX_QUIC_HEADER_SIZE 128

/* Maximum short header size:
 * 1 (first byte) + 20 (DCID max) + 4 (PN max) = 25 bytes
 */
#define MAX_QUIC_SHORT_HEADER_SIZE 25

/* RFC 9002 Section 6.1.1: packet reordering threshold */
#define QUIC_PACKET_THRESHOLD   3

/* RFC 9002 Section 6.2.2: Initial RTT estimate used before any RTT sample
 * has been measured. 333 ms is the value mandated by the RFC. It is used
 * to compute the first PTO timeout and to seed smoothed_rtt / rtt_var in
 * quic_recovery_init() before any real measurement is available. Once the
 * first ACK is received, smoothed_rtt is replaced with the actual sample
 * and this constant is no longer used.
 */
#define QUIC_INITIAL_RTT_US         333000U   /* 333 ms in microseconds */

/* RFC 9002 Section 6.1.2: Multiplier for the time-based loss threshold.
 * Represents 9/8 = 1.125, scaled by 1000 to avoid floating point.
 * A packet is declared lost if it was sent more than
 * (SRTT * QUIC_TIME_THRESHOLD / 1000) ago.
 */
#define QUIC_TIME_THRESHOLD         1125U

/* Minimum time granularity for loss detection timers (1 ms in microseconds).
 * Prevents the loss delay from collapsing to zero on very low-latency links.
 */
#define QUIC_GRANULARITY_US         1000U

/* Max ACK delay assumed from peer (ms) when not yet negotiated */
#define QUIC_MAX_ACK_DELAY_MS   25

/**
 * Sent-packet history slots kept free of stream data packets, so that
 * ack-eliciting control packets sent from paths that cannot back off never
 * have to evict an in-flight stream entry. Stream data sends refuse to use
 * these slots and return -EAGAIN instead.
 */
#define QUIC_SENT_PKT_HISTORY_RESERVE 4

BUILD_ASSERT(QUIC_SENT_PKT_HISTORY_RESERVE < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE,
	     "The reserve must leave room for stream data packets");

/** One range of packet numbers acknowledged by an ACK frame */
struct quic_ack_range {
	uint64_t start;  /* lowest acked pkt_num in this range (inclusive) */
	uint64_t end;    /* highest acked pkt_num in this range (inclusive) */
};

/**
 * Information about a sent packet for RTT measurement and loss detection.
 * This is stored in a ring buffer per packet number space.
 */
struct quic_sent_pkt_info {
	/** Packet number */
	uint64_t pkt_num;

	/** Time packet was sent (k_uptime_get() value in ms) */
	int64_t sent_time;

	/** Secret level that protected this packet when it was sent. */
	uint8_t level;

	/** Size of packet in bytes (for bytes_in_flight tracking) */
	uint16_t sent_bytes;

	/** True if this packet contains ack-eliciting frames */
	bool ack_eliciting;

	/** True if packet is still in flight (not yet acked/lost) */
	bool in_flight;

	/** True if loss detection queued this frame for retransmission */
	bool retransmit_pending;

	/** True if this packet is a DPLPMTUD probe. */
	bool dplpmtud_probe;

	/** UDP payload size targeted by this DPLPMTUD probe. */
	uint16_t dplpmtud_probe_size;

	/* Stream frame carried by this packet (for retransmission).
	 * Only valid when has_stream_frame is true.
	 * One STREAM frame per packet is assumed, which matches the
	 * current quic_stream_send() behaviour.
	 */
	bool has_stream_frame;

	/* RESET_STREAM frame carried by this packet, sent again from the
	 * values below when the packet is lost, until one RESET_STREAM for
	 * the stream is acknowledged. A packet carries either this or a
	 * STREAM frame.
	 */
	bool has_reset_stream;

	uint64_t stream_id;

	union {
		/* When has_stream_frame is true */
		struct {
			uint64_t stream_offset;   /* byte offset within the stream */
			uint16_t stream_data_len; /* payload bytes in this frame */
			bool stream_fin;
		};

		/* When has_reset_stream is true */
		struct {
			uint64_t reset_final_size;
			uint64_t reset_error_code;
		};
	};
};

#include "quic_tls.h"

enum quic_handshake_status {
	QUIC_HANDSHAKE_IN_PROGRESS = 0,
	QUIC_HANDSHAKE_COMPLETED,
};

/* Cipher suite identifiers */
enum quic_cipher_algo {
	QUIC_CIPHER_AES_128_GCM = 0,
	QUIC_CIPHER_AES_256_GCM,
	QUIC_CIPHER_CHACHA20_POLY1305,
	QUIC_CIPHER_AES_128_CCM
};

enum quic_hash_algo {
	QUIC_HASH_SHA256 = 0,
	QUIC_HASH_SHA384
};

enum quic_frame_type {
	QUIC_FRAME_TYPE_PADDING = 0x00,
	QUIC_FRAME_TYPE_PING = 0x01,
	QUIC_FRAME_TYPE_ACK = 0x02,
	QUIC_FRAME_TYPE_ACK_ECN = 0x03,
	QUIC_FRAME_TYPE_RESET_STREAM = 0x04,
	QUIC_FRAME_TYPE_STOP_SENDING = 0x05,
	QUIC_FRAME_TYPE_CRYPTO = 0x06,
	QUIC_FRAME_TYPE_NEW_TOKEN = 0x07,
	QUIC_FRAME_TYPE_STREAM_BASE = 0x08, /* 0x08 - 0x0f */
	QUIC_FRAME_TYPE_STREAM_END = 0x0f,
	QUIC_FRAME_TYPE_MAX_DATA = 0x10,
	QUIC_FRAME_TYPE_MAX_STREAM_DATA = 0x11,
	QUIC_FRAME_TYPE_MAX_STREAMS_BIDI = 0x12,
	QUIC_FRAME_TYPE_MAX_STREAMS_UNI = 0x13,
	QUIC_FRAME_TYPE_DATA_BLOCKED = 0x14,
	QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED = 0x15,
	QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI = 0x16,
	QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI = 0x17,
	QUIC_FRAME_TYPE_NEW_CONNECTION_ID = 0x18,
	QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID = 0x19,
	QUIC_FRAME_TYPE_PATH_CHALLENGE = 0x1a,
	QUIC_FRAME_TYPE_PATH_RESPONSE = 0x1b,
	QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT = 0x1c,
	QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION = 0x1d,
	QUIC_FRAME_TYPE_HANDSHAKE_DONE = 0x1e
};

enum quic_error_code {
	QUIC_ERROR_NO_ERROR = 0x00,                  /* Graceful close, no error */
	QUIC_ERROR_INTERNAL_ERROR = 0x01,            /* Implementation bug */
	QUIC_ERROR_CONNECTION_REFUSED = 0x02,        /* Server refused connection */
	QUIC_ERROR_FLOW_CONTROL_ERROR = 0x03,        /* Flow control violation */
	QUIC_ERROR_STREAM_LIMIT_ERROR = 0x04,        /* Stream limit exceeded */
	QUIC_ERROR_STREAM_STATE_ERROR = 0x05,        /* Invalid stream state */
	QUIC_ERROR_FINAL_SIZE_ERROR = 0x06,          /* Final size mismatch */
	QUIC_ERROR_FRAME_ENCODING_ERROR = 0x07,      /* Malformed frame */
	QUIC_ERROR_TRANSPORT_PARAMETER_ERROR = 0x08, /* Invalid transport parameters */
	QUIC_ERROR_CONNECTION_ID_LIMIT_ERROR = 0x09, /* Too many connection IDs */
	QUIC_ERROR_PROTOCOL_VIOLATION = 0x0a,        /* General protocol violation */
	QUIC_ERROR_INVALID_TOKEN = 0x0b,             /* Invalid Retry token */
	QUIC_ERROR_APPLICATION_ERROR = 0x0c,         /* Application-layer error (generic */
	QUIC_ERROR_CRYPTO_BUFFER_EXCEEDED = 0x0d,    /* Crypto buffer overflow */
	QUIC_ERROR_KEY_UPDATE_ERROR = 0x0e,          /* Key update failure */
	QUIC_ERROR_AEAD_LIMIT_REACHED = 0x0f,        /* Encryption limit reached */
	QUIC_ERROR_NO_VIABLE_PATH = 0x10,            /* No working network path */
	/* TLS alert codes are mapped to 0x100 + alert_code (RFC 9001 Section 4.8) */
	QUIC_ERROR_CRYPTO_BASE = 0x100,
};

/* From RFC 8446 Section 6, TLS alert codes that can be sent in QUIC CONNECTION_CLOSE */
enum quic_tls_error_code {
	QUIC_CRYPTO_ERROR_CLOSE_NOTIFY = 0,
	QUIC_CRYPTO_ERROR_UNEXPECTED_MESSAGE = 10,
	QUIC_CRYPTO_ERROR_BAD_RECORD_MAC = 20,
	QUIC_CRYPTO_ERROR_RECORD_OVERFLOW = 22,
	QUIC_CRYPTO_ERROR_HANDSHAKE_FAILURE = 40,
	QUIC_CRYPTO_ERROR_BAD_CERTIFICATE = 42,
	QUIC_CRYPTO_ERROR_UNSUPPORTED_CERTIFICATE = 43,
	QUIC_CRYPTO_ERROR_CERTIFICATE_REVOKED = 44,
	QUIC_CRYPTO_ERROR_CERTIFICATE_EXPIRED = 45,
	QUIC_CRYPTO_ERROR_CERTIFICATE_UNKNOWN = 46,
	QUIC_CRYPTO_ERROR_ILLEGAL_PARAMETER = 47,
	QUIC_CRYPTO_ERROR_UNKNOWN_CA = 48,
	QUIC_CRYPTO_ERROR_ACCESS_DENIED = 49,
	QUIC_CRYPTO_ERROR_DECODE_ERROR = 50,
	QUIC_CRYPTO_ERROR_DECRYPT_ERROR = 51,
	QUIC_CRYPTO_ERROR_PROTOCOL_VERSION = 70,
	QUIC_CRYPTO_ERROR_INSUFFICIENT_SECURITY = 71,
	QUIC_CRYPTO_ERROR_INTERNAL_ERROR = 80,
	QUIC_CRYPTO_ERROR_INAPPROPRIATE_FALLBACK = 86,
	QUIC_CRYPTO_ERROR_USER_CANCELED = 90,
	QUIC_CRYPTO_ERROR_MISSING_EXTENSION = 109,
	QUIC_CRYPTO_ERROR_UNSUPPORTED_EXTENSION = 110,
	QUIC_CRYPTO_ERROR_UNRECOGNIZED_NAME = 112,
	QUIC_CRYPTO_ERROR_BAD_CERTIFICATE_STATUS_RESPONSE = 113,
	QUIC_CRYPTO_ERROR_UNKNOWN_PSK_IDENTITY = 115,
	QUIC_CRYPTO_ERROR_CERTIFICATE_REQUIRED = 116,
	QUIC_CRYPTO_ERROR_NO_APPLICATION_PROTOCOL = 120,
};

/* Transport parameter IDs from RFC 9000 Section 18.2 */
#define QUIC_ORIGINAL_DESTINATION_CONNECTION_ID   0x00
#define QUIC_MAX_IDLE_TIMEOUT                     0x01
#define QUIC_MAX_UDP_PAYLOAD_SIZE                 0x03
#define QUIC_INITIAL_MAX_DATA                     0x04
#define QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL   0x05
#define QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE  0x06
#define QUIC_INITIAL_MAX_STREAM_DATA_UNI          0x07
#define QUIC_INITIAL_MAX_STREAMS_BIDI             0x08
#define QUIC_INITIAL_MAX_STREAMS_UNI              0x09
#define QUIC_INITIAL_SOURCE_CONNECTION_ID         0x0f
#define QUIC_RETRY_SOURCE_CONNECTION_ID           0x10

/* The highest stream limit, as a larger one would allow stream IDs that do
 * not fit in a variable-length integer (RFC 9000 ch. 4.6)
 */
#define QUIC_MAX_STREAMS_LIMIT BIT64(60)

enum quic_address_token_type {
	QUIC_TOKEN_NONE = 0,
	QUIC_TOKEN_RETRY = 1,
	QUIC_TOKEN_NEW = 2,
};

struct quic_token_validation {
	enum quic_address_token_type type;
	uint8_t orig_dcid[MAX_CONN_ID_LEN];
	uint8_t orig_dcid_len;
};

/* RFC 8899 DPLPMTUD for QUIC uses 1200-byte UDP payloads as the base size. */
#define QUIC_DPLPMTUD_BASE_PLPMTU NET_DPLPMTUD_BASE_PLPMTU

/** A list of secure tags that TLS context should use. */
struct sec_tag_list {
	/** An array of secure tags referencing TLS credentials. */
	sec_tag_t sec_tags[CONFIG_QUIC_TLS_MAX_CREDENTIALS];

	/** Number of configured secure tags. */
	int sec_tag_count;
};

/** TLS context information. */
struct quic_tls_context {
	/** Associated QUIC endpoint. */
	struct quic_endpoint *ep;

	/** Socket type. */
	enum net_sock_type type;

	/** Secure protocol version running on TLS context. */
	enum net_ip_protocol_secure tls_version;

	/** Socket flags passed to a socket call. */
	int flags;

	/** Indicates whether socket is in error state at TLS level. */
	int error;
	const char *error_msg;

	/** Information whether TLS handshake is complete or not. */
	struct k_sem tls_established;

	/* TLS socket mutex lock. */
	struct k_mutex *lock;

	/** TLS specific option values. */
	struct {
		/** Select which credentials to use with TLS. */
		struct sec_tag_list sec_tag_list;

		/** 0-terminated list of allowed ciphersuites (Mbed TLS format).
		 * TODO: this is not used for anything yet
		 */
		int ciphersuites[CONFIG_QUIC_TLS_MAX_CIPHERSUITES + 1];

		/** Peer verification level. */
		int8_t verify_level;

		/** Indicating on whether DER certificates should not be copied
		 * to the heap.
		 */
		int8_t cert_nocopy;

		/** NULL-terminated list of allowed application layer
		 * protocols.
		 */
		const char *alpn_list[ALPN_MAX_PROTOCOLS + 1];

		/** Client SNI hostname (RFC 6066 server_name); empty = not sent. */
		char hostname[QUIC_TLS_MAX_HOSTNAME_LEN];

#if defined(CONFIG_QUIC_TLS_CERT_VERIFY_CALLBACK)
		struct tls_cert_verify_cb cert_verify;
#endif /* CONFIG_NET_SOCKETS_TLS_CERT_VERIFY_CALLBACK */
	} options;

	/* Current TLS state */
	enum quic_tls_state state;

	/* Key schedule */
	struct tls13_key_schedule ks;

	/* Handshake transcript (accumulated handshake messages) */
	uint8_t transcript_buffer[CONFIG_QUIC_TLS_TRANSCRIPT_BUF_LEN];
	size_t transcript_len;

	/* Random values */
	uint8_t client_random[32];
	uint8_t server_random[32];
	bool client_hello_prepared;

	/* Cipher suites actually offered in the ClientHello we sent. The
	 * ServerHello must select one of these (RFC 8446 ch. 4.1.3); the
	 * offer can be narrower than the configured list, e.g. an external
	 * PSK excludes suites whose hash does not match the key.
	 */
	uint16_t offered_suites[3];
	uint8_t offered_suite_count;

	/* PSK configuration and negotiated use. The PSK is either externally
	 * provisioned (TLS_CREDENTIAL_PSK) or carried over from a session
	 * ticket; psk_is_resumption records which, as the binder label
	 * depends on it (RFC 8446 Section 7.1).
	 */
	const uint8_t *psk;
	size_t psk_len;
	const uint8_t *psk_identity;
	size_t psk_identity_len;
	bool psk_configured;
	bool psk_is_resumption;
	bool psk_offered;
	bool use_psk_key_schedule;
	bool early_data_offered;
	bool early_data_accepted;
	bool early_data_rejected;
	bool session_state_valid;
	bool issue_session_tickets;
	uint32_t max_early_data_size;
	uint8_t resumption_master_secret[QUIC_HASH_MAX_LEN];
	size_t resumption_master_secret_len;
	struct quic_session_state session_state;

	/* Certificate request context */
#define QUIC_CERT_REQ_CONTEXT_LEN 8
	uint8_t cert_request_context[QUIC_CERT_REQ_CONTEXT_LEN];
	uint8_t cert_request_context_len;

	/* Key exchange (ECDHE with secp256r1 or x25519) */
	psa_key_id_t ecdh_key_id;
	uint8_t ecdh_public_key[65];  /* Uncompressed point */
	size_t ecdh_public_key_len;
	uint8_t peer_public_key[65];
	size_t peer_public_key_len;
	/* Second client key_share offer (secp256r1), held alongside the primary
	 * x25519 offer in ecdh_key_id until the ServerHello selects a group; the
	 * unselected key is then destroyed. Server side leaves this unused.
	 */
	psa_key_id_t ecdh_key_id2;
	uint8_t ecdh_public_key2[65];
	size_t ecdh_public_key2_len;
	uint8_t shared_secret[32];

	/* Certificates (for server or client auth) */
	const uint8_t *my_cert;      /* DER-encoded certificate */
	size_t my_cert_len;

	psa_key_id_t signing_key_id;  /* Imported signing key */

	/* Intermediate certificate chain (sec_tags resolved at handshake time) */
	sec_tag_t cert_chain_tags[CONFIG_QUIC_TLS_MAX_CERT_CHAIN_DEPTH];
	size_t cert_chain_count;

	/* CA chain (for peer verification) */
	bool ca_cert;

	/* Client certificate request settings (in server-side) */
	bool expecting_client_cert;

	/* Whether server requested a certificate from the client (in client side) */
	bool server_requested_cert;

	/* Received peer certificate for verification */
	uint8_t peer_cert[CONFIG_QUIC_TLS_MAX_CERT_SIZE];
	size_t peer_cert_len;

	/* Set once the peer's CertificateVerify has been checked against
	 * peer_cert. Without it a certificate proves nothing, since anyone can
	 * replay someone else's certificate.
	 */
	bool peer_cert_verified;

	/* QUIC transport parameters */
#define MAX_QUIC_TP_LEN 256
	uint8_t local_tp[MAX_QUIC_TP_LEN];
	size_t local_tp_len;
	uint8_t peer_tp[MAX_QUIC_TP_LEN];
	size_t peer_tp_len;

	/* Negotiated ALPN protocol (pointer into alpn_list) */
	const char *negotiated_alpn;

	/* Callbacks */
	quic_tls_secret_cb secret_cb;
	quic_tls_send_cb send_cb;
	void *user_data;

#if defined(CONFIG_MBEDTLS)
#if defined(MBEDTLS_X509_CRT_PARSE_C)
	/** Mbed TLS structure for CA chain. */
	mbedtls_x509_crt ca_chain;

	/** Mbed TLS structure for own certificate. */
	mbedtls_x509_crt own_cert;

	/** Mbed TLS structure for own private key. */
	mbedtls_pk_context priv_key;
#endif /* MBEDTLS_X509_CRT_PARSE_C */
#endif /* CONFIG_MBEDTLS */

	/** Information whether TLS context was initialized. */
	bool is_initialized : 1;

	/** Information whether TLS handshake is currently in progress. */
	bool handshake_in_progress : 1;

	/** Session ended at the TLS/DTLS level. */
	bool session_closed : 1;
};

struct quic_hp_cipher {
	psa_key_id_t key_id;      /* Header protection key ID */
	psa_algorithm_t algo;     /* Cipher algorithm type */
	psa_key_type_t key_type;  /* Cipher key type */
	int cipher_algo;
	bool initialized;
};

#define TLS13_AEAD_NONCE_LENGTH 12

struct quic_pp_cipher {
	psa_key_id_t key_id;  /* Packet protection key ID */
	psa_algorithm_t algo;     /* Cipher algorithm type */
	psa_key_type_t key_type;  /* Cipher key type */
	int cipher_algo;
	int cipher_mode;
	uint8_t iv[TLS13_AEAD_NONCE_LENGTH];
	int iv_len;
	bool initialized;
};

struct quic_ciphers {
	struct quic_hp_cipher hp; /* Header protection cipher */
	struct quic_pp_cipher pp; /* Packet protection cipher */
};

/** QUIC cryptographic context */
struct quic_crypto_context {
	/** Ciphers used for packet protection and header protection.
	 */
	struct quic_ciphers tx; /* Ciphers for transmitting */
	struct quic_ciphers rx; /* Ciphers for receiving */

	/** Are the settings initialized
	 */
	bool initialized;

	/** The keys of this level were discarded for good (RFC 9001
	 * ch. 4.9) and must not be set up again for this connection.
	 */
	bool discarded;
};

/**
 * RFC 9001 Section 6 key update state for 1-RTT packet protection.
 * Only the packet protection key and IV rotate on an update; the header
 * protection keys are derived once and never change.
 */
struct quic_key_update {
	/** Current-generation 1-RTT traffic secrets. Advanced in place with
	 * the "quic ku" label on every update, so the next generation can
	 * always be derived but older ones cannot be recovered.
	 */
	uint8_t rx_secret[QUIC_HASH_MAX_LEN];
	uint8_t tx_secret[QUIC_HASH_MAX_LEN];
	size_t secret_len;
	psa_algorithm_t hash_alg;
	int cipher_algo;

	/** Previous-generation RX packet protection, kept so packets
	 * reordered from before the latest update still decrypt.
	 */
	struct quic_pp_cipher prev_rx_pp;

	/** Next-generation RX packet protection and the secret it was keyed
	 * from, derived once on the first phase mismatch and retained across
	 * failed trial decrypts (RFC 9001 Section 6.3), consumed when an
	 * update commits. Caching keeps a forged phase bit as cheap to
	 * reject as any other forged packet.
	 */
	struct quic_pp_cipher next_rx_pp;
	uint8_t next_rx_secret[QUIC_HASH_MAX_LEN];

	/** Lowest packet number decrypted in the current RX key phase.
	 * Packets below it with a flipped phase bit belong to the previous
	 * generation, at or above it to the next one.
	 */
	uint64_t rx_phase_first_pn;

	/** First packet number sent in the current TX key phase. */
	uint64_t tx_phase_first_pn;

	/** Key phase bit expected on received packets. */
	uint8_t rx_phase;

	/** Key phase bit set on sent packets. */
	uint8_t tx_phase;

	/** The peer has acknowledged a packet sent in the current TX phase.
	 * RFC 9001 Section 6.1 requires this before a new update may be
	 * initiated.
	 */
	bool tx_phase_acked;

	bool initialized;
};

/**
 * Out-of-order CRYPTO frame segment metadata.
 * Data is stored directly into the reassembly buffer at the correct offset.
 */
struct quic_crypto_ooo_seg {
	uint32_t offset;  /* Byte offset in CRYPTO stream */
	uint16_t len;     /* Length of this segment */
	bool valid;       /* Slot in use */
};

BUILD_ASSERT(CONFIG_QUIC_CRYPTO_RX_BUFFER_SIZE <= UINT16_MAX,
	     "CRYPTO RX buffer must fit quic_crypto_ooo_seg.len");
BUILD_ASSERT(CONFIG_QUIC_CRYPTO_RX_BUFFER_SIZE <= UINT32_MAX,
	     "CRYPTO RX buffer must fit quic_crypto_ooo_seg.offset");

/**
 * Crypto stream state per encryption level
 */
struct quic_crypto_stream {
	uint32_t tx_offset;  /* Next byte to send */
	uint32_t rx_offset;  /* Next byte expected (contiguous data up to here) */
	uint32_t tls_offset; /* Bytes already passed to TLS processing */
	size_t rx_buffer_len;
};

#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
struct quic_deferred_crypto_payload {
	size_t len;
	bool valid;
	uint8_t data[CONFIG_QUIC_TX_BUFFER_SIZE];
};
#endif /* CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT */

#if defined(CONFIG_QUIC_0RTT)
#define QUIC_MAX_DEFERRED_0RTT_PACKETS 4

struct quic_deferred_0rtt_packet {
	size_t len;
	size_t total_len;
	size_t pn_offset;
	uint8_t data[CONFIG_QUIC_ENDPOINT_PENDING_DATA_LEN];
};
#endif /* CONFIG_QUIC_0RTT */

/** Result of decrypting one protected packet */
struct quic_decrypted_packet {
	uint8_t *payload;           /* Decrypted frames */
	size_t payload_len;         /* Length of decrypted payload */
	uint64_t packet_number;     /* Full reconstructed packet number */
	enum quic_packet_type type; /* Packet type */
	uint8_t first_byte;         /* Header byte with protection removed */
};

/**
 * Long header information parsed from an incoming packet, used for initial
 * processing before we know which endpoint it belongs to.
 */
struct quic_long_header_info {
	uint8_t *packet;
	enum quic_packet_type ptype;
	uint32_t version;
	const uint8_t *dst_conn_id;
	const uint8_t *src_conn_id;
	const uint8_t *token;
	uint8_t dst_conn_id_len;
	uint8_t src_conn_id_len;
	size_t token_len;
	size_t payload_len;
	size_t total_len;
	size_t pn_offset;
};

/* A peer can leave at most as many stream IDs of a type unused as it may
 * still open, and that is bounded by the streams we allow it.
 */
#define QUIC_STREAM_SEQ_GAPS_MAX MAX(CONFIG_QUIC_MAX_STREAMS_BIDI, CONFIG_QUIC_MAX_STREAMS_UNI)

/**
 * The sequence numbers of one type of peer-initiated streams that have been
 * opened: every number below @a next, except the @a gap_count numbers in
 * @a gaps. A gap is a stream that a higher one opened implicitly (RFC 9000
 * ch. 2.1) and that has not been used yet.
 */
struct quic_stream_seq_set {
	uint64_t next;
	uint64_t gaps[QUIC_STREAM_SEQ_GAPS_MAX];
	uint8_t gap_count;
};

/* A stream followed after its close for the data the peer still sends on it */
struct quic_closed_stream_rx {
	uint64_t stream_id; /* QUIC_STREAM_ID_UNASSIGNED when the entry is free */
	uint64_t received;  /* Highest offset received, all of it credited */
	uint64_t limit;     /* MAX_STREAM_DATA the stream was given */
};

/**
 * QUIC endpoint information
 */
struct quic_endpoint {
	/**
	 * First element is reserved for slab allocator's internal use.
	 */
	intptr_t internal_use_only;

	/** Reference count.
	 */
	atomic_t refcount;

	/** Slab pointer from where it belongs to */
	struct k_mem_slab *slab;

	/** Index of this endpoint pointer in the endpoints array. This
	 * is used to traverse allocated endpoints in the slab.
	 */
	int slab_index;

	/** Stream list node */
	sys_snode_t node;

	/** Parent endpoint, if any. If the endpoint is listening, a new
	 * endpoint is created for each incoming connection, and the
	 * parent points to the listening endpoint.
	 */
	struct quic_endpoint *parent;

	/** Cryptographic context for this endpoint.
	 */
	struct {
		/** TLS context for this endpoint (embedded, not pointer).
		 */
		struct quic_tls_context tls;

		struct quic_crypto_context initial;
		struct quic_crypto_context handshake;
		struct quic_crypto_context application;
		struct quic_crypto_context early;

		/** Key update state for the application level */
		struct quic_key_update ku;

		/** Crypto stream state per level (Initial, Handshake, 1-RTT) */
		struct quic_crypto_stream stream[3];

		/** TX buffer for outgoing packets */
		uint8_t tx_buffer[CONFIG_QUIC_TX_BUFFER_SIZE];

		/**
		 * Shared RX reassembly buffer for CRYPTO frames.
		 * Since handshake progresses sequentially through levels,
		 * a single buffer is shared. When advancing to a new level,
		 * reset rx_buf_level and rx_buf_len.
		 */
		uint8_t rx_buffer[CONFIG_QUIC_CRYPTO_RX_BUFFER_SIZE];
		uint32_t rx_buf_len;           /* Highest byte offset written + 1 */
		enum quic_secret_level rx_buf_level; /* Current level using buffer */

		/** Out-of-order segment tracking (shared across levels) */
		struct quic_crypto_ooo_seg ooo[CONFIG_QUIC_CRYPTO_OOO_SLOTS];

#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
		/** Deferred CRYPTO frame payloads for Initial and Handshake levels.
		 * TLS send callbacks currently emit CRYPTO data only at these two
		 * levels, so two slots preserve ordering without growing every
		 * endpoint by an unused Application-level buffer.
		 */
		struct quic_deferred_crypto_payload pending[2];
#endif /* CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT */
	} crypto;

#if defined(CONFIG_NET_STATISTICS_QUIC)
	/** Per-endpoint staging stats used before an accepted connection gets its own context. */
	struct net_stats_quic stats;
#endif /* CONFIG_NET_STATISTICS_QUIC */

	/** Largest packet number tracking per encryption level for TX */
	struct {
		uint64_t initial;
		uint64_t handshake;
		uint64_t application;
	} tx_pn;

	/** Largest packet number tracking per encryption level for RX */
	struct {
		uint64_t initial;
		uint64_t handshake;
		uint64_t application;
	} rx_pn;

	/** The Initial and the Handshake packet of the peer whose frames
	 * are being handled, when it asks for an acknowledgment: a reply at
	 * that level carries it, and it is sent alone when there is none.
	 * Indexed by the level, under send_lock.
	 */
	struct {
		uint64_t pkt_num;
		bool pending;
	} handshake_ack[2];

	/** The real UDP socket to use when sending QUIC data to peer.
	 * Different QUIC connections may share the same UDP socket.
	 */
	int sock;

	/** Remote address of the endpoint.
	 */
	struct net_sockaddr_storage remote_addr;

	/** Local address of the endpoint.
	 */
	struct net_sockaddr_storage local_addr;

	/** Peer connection id length.
	 */
	uint8_t peer_cid_len;

	/** Peer connection id.
	 */
	uint8_t peer_cid[MAX_CONN_ID_LEN];

	/** My connection id length.
	 */
	uint8_t my_cid_len;

	/** My connection id.
	 */
	uint8_t my_cid[MAX_CONN_ID_LEN];

	/** Original destination connection id from peer.
	 */
	uint8_t peer_orig_dcid[MAX_CONN_ID_LEN];

	/** Original connection id length.
	 */
	uint8_t peer_orig_dcid_len;

	/** Address-validation token state. */
	struct {
		uint8_t initial[CONFIG_QUIC_TOKEN_MAX_LEN];
		uint8_t client_initial_dcid[MAX_CONN_ID_LEN];
		uint8_t retry_source_cid[MAX_CONN_ID_LEN];
		uint16_t initial_len;
		uint8_t initial_type;
		uint8_t client_initial_dcid_len;
		uint8_t retry_source_cid_len;
		bool retry_seen;
		bool retry_used;
	} token;

	/** Pending data buffer for this endpoint.
	 */
	struct {
		/** Mutex to protect pending data buffer.
		 */
		struct k_mutex lock;

		/** Position in the pending data buffer.
		 */
		int pos;

		/** Length of pending data in the buffer.
		 */
		int len;

		/** Pending data we have received on this endpoint but not yet
		 * processed.
		 */
		uint8_t data[CONFIG_QUIC_ENDPOINT_PENDING_DATA_LEN];
	} pending;

#if defined(CONFIG_QUIC_0RTT)
	struct {
		struct quic_deferred_0rtt_packet packets[QUIC_MAX_DEFERRED_0RTT_PACKETS];
		uint8_t count;
	} deferred_0rtt;
#endif /* CONFIG_QUIC_0RTT */

	/** Peer connection id pool */
	struct {
		uint8_t cid[MAX_CONN_ID_LEN];
		uint8_t cid_len;
		uint64_t seq_num;
		uint8_t stateless_reset_token[16];
		bool active;
	} peer_cid_pool[CONFIG_QUIC_MAX_PEER_CIDS];

	/** Tracks the highest retire_prior_to seen
	 */
	uint64_t peer_cid_retire_prior_to;

	/** Connection-level flow control, TX (sending to peer) */
	struct {
		uint64_t max_data;       /* Max data peer allows us to send */
		uint64_t bytes_sent;     /* Total bytes sent on all streams */
		uint64_t blocked_sent;   /* max_data value when DATA_BLOCKED was last sent */
	} tx_fc;

	/** Connection-level flow control, RX (receiving from peer) */
	struct {
		uint64_t max_data;       /* Max data we allow peer to send */
		uint64_t bytes_received; /* Connection flow-control credit consumed */
		uint64_t max_data_sent;  /* Last MAX_DATA value we sent */
		/* Protects max_data and max_data_sent, which the application
		 * thread grows as it reads and the receive thread as data is
		 * dropped or streams are reset.
		 */
		struct k_spinlock lock;
		/* Streams closed by the application before their final size
		 * was known: what the peer still sends on them is charged to
		 * the connection window by the peer and is credited back here
		 * as it arrives (RFC 9000 ch. 4.5).
		 */
		struct quic_closed_stream_rx closed[CONFIG_QUIC_MAX_STREAMS_BIDI +
						    CONFIG_QUIC_MAX_STREAMS_UNI];
		uint16_t closed_next; /* Entry taken over once all are in use */
	} rx_fc;

#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
	/** Server anti-amplification state before peer address validation. */
	struct {
		uint32_t bytes_received;
		uint32_t bytes_sent;
		bool validated;
	} anti_amplification;
#endif /* CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT */

	/** RETIRE_CONNECTION_ID frames that could not be sent when their CID
	 * was dropped, because the reply budget of the payload that retired
	 * them was used up or the send itself failed. They are sent from the
	 * budget of later payloads, so the retirement is delayed, never lost.
	 */
	struct {
		struct k_spinlock lock;
		uint64_t seq[CONFIG_QUIC_MAX_PEER_CIDS];
		uint8_t count;
	} retire_backlog;

	/** Stream-count limits, how many streams we allow the peer to open.
	 * Mirrored from our own transport parameters and grown in response to
	 * STREAMS_BLOCKED frames (RFC 9000 ch. 19.14 / 4.6).
	 */
	struct {
		uint64_t max_bidi;   /* Current bidi stream limit advertised to peer */
		uint64_t max_uni;    /* Current uni stream limit advertised to peer */
		uint64_t open_bidi;  /* peer-initiated bidi streams currently open */
		uint64_t open_uni;   /* peer-initiated uni  streams currently open */
		uint64_t total_bidi; /* peer-initiated bidi streams ever opened */
		uint64_t total_uni;  /* peer-initiated uni  streams ever opened */
		/* A limit was raised and MAX_STREAMS not sent yet: it goes
		 * out once the payload that raised it is handled.
		 */
		bool max_bidi_pending;
		bool max_uni_pending;
		/* Which peer-initiated streams were opened, so that a late
		 * frame for a closed one does not open it again.
		 */
		struct quic_stream_seq_set opened_bidi;
		struct quic_stream_seq_set opened_uni;
	} rx_sl;

	/** The limits the peer set on the streams opened here, kept in
	 * peer_params, as far as the peer was told that they block us
	 * (RFC 9000 ch. 4.6).
	 */
	struct {
		uint64_t blocked_sent_bidi; /* bidi limit STREAMS_BLOCKED was last sent for */
		uint64_t blocked_sent_uni;  /* uni limit STREAMS_BLOCKED was last sent for */
	} tx_sl;

	/** Peer's transport parameters */
	struct {
		uint64_t initial_max_data;
		uint64_t initial_max_stream_data_bidi_local;
		uint64_t initial_max_stream_data_bidi_remote;
		uint64_t initial_max_stream_data_uni;
		uint64_t initial_max_streams_bidi;
		uint64_t initial_max_streams_uni;
		uint64_t max_idle_timeout;
		uint16_t max_udp_payload_size;
		uint64_t max_streams_bidi;
		uint64_t max_streams_uni;
		bool parsed;
	} peer_params;

	/** Idle timeout tracking */
	struct {
		/** Protects last_rx_time, pto_floor_ms, negotiated_timeout_ms,
		 * idle_timeout_disabled and ack_eliciting_sent. The sending
		 * and receiving threads write them and the idle timeout check
		 * reads them. Nothing else is locked while it is held.
		 */
		struct k_spinlock lock;

		/** Start of the current idle period (in milliseconds): the
		 * last time a packet from the peer was received and
		 * authenticated, or the time the first ack-eliciting packet
		 * after that was sent.
		 */
		int64_t last_rx_time;

		/** Three PTO periods (milliseconds), the lower bound of the
		 * idle timeout. Updated with the RTT estimate.
		 */
		uint64_t pto_floor_ms;

		/** Negotiated idle timeout (milliseconds)
		 *  = MIN(our max_idle_timeout, peer's max_idle_timeout)
		 */
		uint64_t negotiated_timeout_ms;

		/** Our advertised max idle timeout (from transport params) */
		uint64_t local_max_idle_timeout_ms;

		/** Flag to disable idle timeout (when negotiated to 0) */
		bool idle_timeout_disabled;

		/** An ack-eliciting packet was sent since the last packet
		 * from the peer was received and authenticated.
		 */
		bool ack_eliciting_sent;
	} idle;

	/** Handshake timeout tracking */
	struct {
		/** Time when the handshake started */
		int64_t start_time;

		/** Maximum time allowed for handshake completion (milliseconds) */
		uint64_t timeout_ms;

		/** Flag indicating handshake is complete */
		bool completed;

		/** Flag indicating the handshake has started, and start_time
		 * with it
		 */
		bool started;

		/** Semaphore to wait for handshake completion */
		struct k_sem sem;
	} handshake;

	/** RTT estimation and congestion control state (RFC 9002) */
	struct {
		/** Smoothed RTT estimate (microseconds) */
		uint64_t smoothed_rtt;

		/** RTT variance (microseconds) */
		uint64_t rtt_var;

		/** Minimum RTT observed (microseconds) */
		uint64_t min_rtt;

		/** Most recent RTT sample (microseconds) */
		uint64_t latest_rtt;

		/** Whether we have a valid RTT sample yet */
		bool rtt_initialized;

		/** Bytes currently in flight (sent but not yet ACKed) */
		uint64_t bytes_in_flight;

		/** Ring buffer of sent packet info for RTT/loss tracking.
		 *  One buffer per packet number space (Initial, Handshake, App).
		 */
		struct quic_sent_pkt_info sent_pkts[3][CONFIG_QUIC_SENT_PKT_HISTORY_SIZE];

		/** Write index for each sent packet ring buffer */
		uint16_t sent_pkts_idx[3];

		/** Largest packet number ACKed per PN space */
		uint64_t largest_acked[3];

		/** Probe Timeout (RFC 9002 Section 6.2) */
		struct k_work_delayable pto_work;

		/** Serializes recovery state updates across TX, RX and PTO contexts */
		struct k_mutex lock;

		/** Deferred release path used when PTO handling needs to drop a ref */
		struct k_work release_work;

		/** Max. PTO count */
		uint32_t max_pto_count;

		/** Incremented on each PTO expiry for backoff */
		uint32_t pto_count;

		/** Suppress further PTO tracking once teardown/close begins */
		bool closing;

		/** Prevent duplicate deferred release submissions */
		bool release_pending;
	} recovery;

	/** Serializes TX packet assembly on crypto.tx_buffer and tx_pn. */
	struct k_mutex send_lock;

	/** DPLPMTUD path handle; probe state lives in the generic path cache. */
	struct {
		struct net_dplpmtud_path path;
	} dplpmtud;

	/** Max TX payload size for this endpoint, based on path MTU discovery.
	 * Initialized to a default value and updated based on peer's
	 * transport parameters and any Path MTU Discovery we perform.
	 */
	uint16_t max_tx_payload_size;

	/** The reference held for the endpoint list of a context has been
	 * dropped. References left are held by whoever is using the endpoint
	 * at the moment. Not a bit field: it is written under contexts_lock,
	 * the bits below are not.
	 */
	bool list_ref_dropped;

	/** The peer closed the connection, which is draining: nothing is
	 * sent to the peer any more (RFC 9000 ch. 10.2.2). Not a bit field,
	 * so that the receive path writes it without touching the bits
	 * below.
	 */
	bool draining;

	/** Is this endpoint in a server role.
	 */
	bool is_server : 1;

	/** Have we notified streams about endpoint closing */
	bool is_closing_notified : 1;

	/** Handshake confirmed (RFC 9001 Section 4.1.2): on the server when
	 * the handshake completes, on the client when HANDSHAKE_DONE is
	 * received. Gates key update initiation.
	 */
	bool handshake_confirmed : 1;
};

struct quic_context;

/* Out-of-order segment, stored until the gap before it is filled */
struct quic_ooo_segment {
	uint64_t offset;
	uint16_t len;
	uint8_t data[CONFIG_QUIC_STREAM_OOO_SEG_SIZE];
};

struct quic_stream_rx_buffer {
	uint8_t data[CONFIG_QUIC_STREAM_RX_BUFFER_SIZE];
	size_t size;           /* Buffer capacity (needed if we change data to be from heap) */
	size_t head;           /* Read position */
	size_t tail;           /* Write position */
	uint64_t read_offset;  /* Stream offset of head */
	bool fin_received;     /* FIN flag seen */

	/* Small fixed queue for out-of-order segments */
	struct quic_ooo_segment ooo[CONFIG_QUIC_STREAM_OOO_SLOTS];
	uint8_t ooo_count;
};

/**
 * Retransmit buffer for sent-but-unACKed stream data.
 *
 * data[0] corresponds to stream byte offset base_offset.
 * As ACKs arrive, base_offset advances and data is compacted.
 * The buffer is full when len == CONFIG_QUIC_STREAM_TX_BUFFER_SIZE.
 */
struct quic_stream_tx_buffer {
	uint8_t  data[CONFIG_QUIC_STREAM_TX_BUFFER_SIZE];
	uint64_t base_offset; /* stream offset of data[0] */
	size_t   len;         /* bytes of unACKed data currently stored */
};

struct quic_stream_tx_ack_segment {
	uint64_t offset;
	uint32_t len;
};

struct quic_stream_state {
	/** State machine context for this stream. Must be the first member.
	 */
	struct smf_ctx ctx;
};

/**
 * QUIC stream information
 */
__net_socket struct quic_stream {
	/** The fifo is used to queue incoming connection requests.
	 */
	intptr_t fifo;

	/** Stream list node */
	sys_snode_t node;

	/** Stream state machine context
	 */
	struct quic_stream_state state;

	/** Stream id.
	 */
	uint64_t id;

	/** Reference count.
	 */
	atomic_t refcount;

	/** Connection id this stream belongs to.
	 */
	struct quic_context *conn;

	/** Endpoint with crypto context for this stream.
	 */
	struct quic_endpoint *ep;

	/** The stream socket id bound to one stream.
	 */
	int sock;

	/** Stream type (combination of direction and initiator)
	 */
	int type;

	/** TX flow control, max data peer allows us to send on this stream */
	uint64_t remote_max_data;

	/** TX flow control, bytes sent on this stream */
	uint64_t bytes_sent;

	/** TX flow control, highest contiguously ACKed stream offset */
	uint64_t bytes_acked;

	/** ACKed TX ranges waiting for earlier gaps to be ACKed too. */
	struct quic_stream_tx_ack_segment acked_ooo[CONFIG_QUIC_STREAM_OOO_SLOTS];
	uint8_t acked_ooo_count;

	/** TX flow control, remote_max_data when STREAM_DATA_BLOCKED was last sent */
	uint64_t blocked_sent;

	/** RX flow control, max data we allow peer to send on this stream */
	uint64_t local_max_data;

	/** RX flow control, stream flow-control credit consumed */
	uint64_t fc_bytes_received;

	/** RX flow control, highest received stream end offset (offset + len) */
	uint64_t highest_offset_received;

	/** RX flow control, bytes of the stream handed back to the connection
	 * window: read by the application, discarded, or never to be read.
	 */
	uint64_t rx_credited;

	/** RX flow control, last MAX_STREAM_DATA value we sent */
	uint64_t local_max_data_sent;

	/**
	 * Error code to use in STOP_SENDING frame (set via setsockopt).
	 * Defaults to QUIC_ERROR_NO_ERROR. The value is opaque to QUIC;
	 * its meaning is defined by the application protocol (e.g. HTTP/3).
	 */
	uint64_t stop_sending_error_code;

	/** Final size of the receiving half, from the peer's FIN or RESET_STREAM */
	uint64_t peer_final_size;

	/** BSD socket private data */
	void *socket_data;

	struct {
		/** Event used to signal incoming data or state changes on this stream */
		struct k_poll_event event;

		/** Signal for recv_event */
		struct k_poll_signal signal;
	} recv;

	struct {
		/** Signal for send readiness (TX buffer has space) */
		struct k_poll_signal signal;
	} send;

	struct {
		/** Condition variable used when receiving data */
		struct k_condvar recv;

		/** Mutex used by condition variable */
		struct k_mutex data_available;
	} cond;

	/** Protects tx_buf, bytes_acked, acked_ooo, tx_reset, tx_final_size,
	 * tx_reset_error_code, tx_fin_sent and tx_fin_acked.
	 */
	struct k_mutex tx_lock;

	/** Final size sent in RESET_STREAM, fixed when tx_reset is set */
	uint64_t tx_final_size;

	/** Error code sent in RESET_STREAM, fixed when tx_reset is set */
	uint64_t tx_reset_error_code;

	/** Application error code of the first RESET_STREAM from the peer,
	 * valid once peer_reset_received is set.
	 */
	uint64_t peer_reset_error_code;

	/** The peer reset the stream, see peer_reset_error_code. Set by the
	 * receive path after the code is stored, read by getsockopt().
	 */
	atomic_t peer_reset_received;

	/** The application closed the stream before its data and FIN were
	 * acknowledged, and the stream kept the reference of the
	 * application, see quic_stream_keep_until_acked().
	 */
	atomic_t tx_kept;

	/** RESET_STREAM sent, on STOP_SENDING or by the application */
	bool tx_reset;

	/** FIN sent, at the end of the data sent */
	bool tx_fin_sent;

	/** A packet with the FIN was acknowledged */
	bool tx_fin_acked;

	/** Receive buffer */
	struct quic_stream_rx_buffer rx_buf;

	/** TX retransmit buffer (sent but not yet ACKed data). */
	struct quic_stream_tx_buffer tx_buf;

	/** Stream priority (to order streams within a connection) */
	uint8_t priority;

	/** Read half shut down via shutdown(SHUT_RD), discard incoming data.
	 * Not a bit-field: the application sets it in shutdown() while the
	 * receive path writes the bit-fields below, and a write to a
	 * bit-field rewrites the bits next to it as well.
	 */
	bool read_closed;

	/** peer_final_size is known (RFC 9000 ch. 4.5). Not a bit-field: it
	 * is written under the stream mutex, the bit-fields below are not.
	 */
	bool final_size_known;

	/** A rejected 0-RTT FIN must be replayed after queued data is resent. */
	bool replay_fin_pending : 1;

	/** RX side of this stream has carried accepted 0-RTT data. */
	bool received_early_data : 1;
};

/** Bits of the flags of a context */
enum quic_context_flag {
	/** A CONNECTION_CLOSE frame was received from the peer */
	QUIC_CONTEXT_PEER_CLOSED,

	/** Close with an application error instead of a transport NO_ERROR */
	QUIC_CONTEXT_APP_CLOSE,
};

/** Index of the counter of our own streams of one direction */
enum quic_stream_id_counter_index {
	QUIC_STREAM_ID_COUNTER_BIDI, /**< Bidirectional streams */
	QUIC_STREAM_ID_COUNTER_UNI,  /**< Unidirectional streams */
	QUIC_STREAM_ID_COUNTER_COUNT,
};

/**
 * QUIC connection information
 */
__net_socket struct quic_context {
	/** The fifo is used to queue incoming connection requests.
	 */
	intptr_t fifo;

	/** Reference count.
	 */
	atomic_t refcount;

	/** Internal lock for protecting this context from multiple access.
	 */
	struct k_mutex lock;

	/** Connection id */
	int id;

	/** The QUIC socket id. If data is sent via this socket, it
	 * will automatically add QUIC headers etc into the data.
	 * The socket number is valid only after handshake is done.
	 */
	int sock;

	/** Endpoints attached to this connection context */
	sys_slist_t endpoints;

	/** Listening endpoint i.e., server endpoint.
	 */
	struct quic_endpoint *listen;

	struct {
		/** Queue of streams waiting to be accepted (server-initiated accepts) */
		struct k_fifo accept_q;

		/** Semaphore signalled when a new connection enters accept_q */
		struct k_sem accept_sem;
	} pending;

	struct {
		/** Queue of incoming streams not yet accepted */
		struct k_fifo stream_q;

		/** Semaphore to signal new incoming streams */
		struct k_sem stream_sem;
	} incoming;

	/** Raised when the peer raises its limit of bidirectional streams or
	 * the connection ends, for a poll() that waits for POLLOUT.
	 */
	struct k_poll_signal stream_credit;

#if defined(CONFIG_NET_STATISTICS_QUIC)
	struct net_stats_quic stats;
	uint64_t stats_started_at_ms;
	struct net_sockaddr_storage stats_local_addr;
	struct net_sockaddr_storage stats_remote_addr;
	bool stats_is_server;
	bool stats_metadata_valid;
#endif /* CONFIG_NET_STATISTICS_QUIC */

	/** Sequence number of the next stream of our own, per direction,
	 * indexed by enum quic_stream_id_counter_index. The IDs of each
	 * stream type are used in order (RFC 9000 ch. 2.1), so the two
	 * directions need their own count. Use quic_stream_id_counter() to
	 * pick one.
	 */
	uint64_t stream_id_counter[QUIC_STREAM_ID_COUNTER_COUNT];

	/** Error code to be passed to application when connection is closed. */
	int error_code;

	/** The connection was closed, by the peer or by its endpoint going
	 * away. Reported as POLLHUP, whether or not streams are still waiting
	 * to be accepted.
	 */
	bool closed;

	/** Bits of enum quic_context_flag. Atomic, as the receive path and
	 * the application each set bits of their own.
	 */
	atomic_t flags;

	/** The CONNECTION_CLOSE frame received from the peer, written before
	 * QUIC_CONTEXT_PEER_CLOSED is set and not after
	 */
	struct quic_peer_close peer_close;

	/** Application error code sent when the connection is closed, written
	 * before QUIC_CONTEXT_APP_CLOSE is set
	 */
	uint64_t app_close_code;

	/** Stream priority */
	uint8_t stream_priority;

	/** Streams connected to this context */
	sys_slist_t streams;

	/** Nothing is accepted on the context any more, neither connections
	 * nor streams: the application closed the socket, or the connection
	 * was never accepted. Written under contexts_lock, where connections
	 * and streams are queued, so not a bit field.
	 */
	bool accept_closed;

	/** The application closed the socket, so the streams it closes are
	 * released at once instead of waiting for the ACKs of their data.
	 * Written under streams_lock, where a closed stream is kept, so not a
	 * bit field.
	 */
	bool app_closed;

	/** Information whether this context is the listening one */
	bool is_listening : 1;
};

/**
 * The counter of our own streams of the direction of a stream ID or a
 * stream type. Both carry the direction in the same bit, so
 * QUIC_STREAM_UNIDIRECTIONAL tests either.
 */
static inline uint64_t *quic_stream_id_counter(struct quic_context *ctx, uint64_t id_or_type)
{
	enum quic_stream_id_counter_index idx =
		(id_or_type & QUIC_STREAM_UNIDIRECTIONAL) != 0U ? QUIC_STREAM_ID_COUNTER_UNI
							       : QUIC_STREAM_ID_COUNTER_BIDI;

	return &ctx->stream_id_counter[idx];
}

/**
 * Tell whether a stream is send-only for this endpoint. Bit 0 of a stream
 * ID is the initiator, 0 for the client and 1 for the server, and bit 1 is
 * set for a unidirectional stream (RFC 9000 ch. 2.1). A unidirectional
 * stream is send-only for the endpoint that opened it.
 */
static inline bool quic_stream_id_is_send_only(const struct quic_endpoint *ep,
					       uint64_t stream_id)
{
	return (stream_id & 2U) != 0U && ((stream_id & 1U) != 0U) == ep->is_server;
}

/**
 * Tell whether a stream is receive-only for this endpoint: a
 * unidirectional stream that the peer opened.
 */
static inline bool quic_stream_id_is_receive_only(const struct quic_endpoint *ep,
						  uint64_t stream_id)
{
	return (stream_id & 2U) != 0U && ((stream_id & 1U) != 0U) != ep->is_server;
}

/**
 * Tell whether a stream was opened by this endpoint, from bit 0 of its ID
 * (RFC 9000 ch. 2.1).
 */
static inline bool quic_stream_id_is_local(const struct quic_endpoint *ep, uint64_t stream_id)
{
	return ((stream_id & 1U) != 0U) == ep->is_server;
}

/* The connection credit the peer has left (RFC 9000 ch. 4.1), read under the
 * lock as the application thread grows the window meanwhile.
 */
static inline uint64_t quic_rx_window_left(struct quic_endpoint *ep)
{
	k_spinlock_key_t key = k_spin_lock(&ep->rx_fc.lock);
	uint64_t left = ep->rx_fc.max_data - ep->rx_fc.bytes_received;

	k_spin_unlock(&ep->rx_fc.lock, key);

	return left;
}

#if defined(CONFIG_QUIC_STATS_HISTORY)
struct quic_closed_context_stats {
	int id;
	int error_code;
	struct net_stats_quic stats;
	struct net_sockaddr_storage local_addr;
	struct net_sockaddr_storage remote_addr;
	uint64_t duration_ms;
	bool is_server;
	bool valid;
};
#endif /* CONFIG_QUIC_STATS_HISTORY */

/**
 * @typedef quic_context_cb_t
 * @brief Callback used while iterating over Quic contexts
 *
 * @param ctx A valid pointer on current Quic context
 * @param user_data A valid pointer on some user data or NULL
 */
typedef void (*quic_context_cb_t)(struct quic_context *ctx,
				  void *user_data);

/**
 * @brief Iterate over Quic context. This is mainly used by net-shell
 * to show information about Quic connections.
 *
 * @param cb Quic context callback
 * @param user_data Caller specific data.
 */
void quic_context_foreach(quic_context_cb_t cb, void *user_data);

#if defined(CONFIG_QUIC_STATS_HISTORY)
/**
 * @typedef quic_closed_context_stats_cb_t
 * @brief Callback used while iterating over closed Quic context statistics.
 *
 * @param stats A valid pointer on current closed Quic context statistics
 * @param user_data A valid pointer on some user data or NULL
 */
typedef void (*quic_closed_context_stats_cb_t)(const struct quic_closed_context_stats *stats,
					       void *user_data);

/**
 * @brief Iterate over stored statistics for closed Quic contexts.
 *
 * Entries are returned from newest to oldest.
 *
 * @param cb Closed Quic context statistics callback
 * @param user_data Caller specific data.
 */
void quic_closed_context_stats_foreach(quic_closed_context_stats_cb_t cb, void *user_data);
#endif /* CONFIG_QUIC_STATS_HISTORY */

/**
 * @typedef quic_endpoint_cb_t
 * @brief Callback used while iterating over Quic endpoints
 *
 * @param ep A valid pointer on current Quic endpoint
 * @param user_data A valid pointer on some user data or NULL
 */
typedef void (*quic_endpoint_cb_t)(struct quic_endpoint *ep,
				   void *user_data);

/**
 * @brief Iterate over Quic context endpoints. This is mainly used by net-shell
 * to show information about Quic endpoints attached to a specific context.
 *
 * @param ctx Quic context
 * @param cb Quic endpoint callback
 * @param user_data Caller specific data.
 */
void quic_context_endpoint_foreach(struct quic_context *ctx,
				   quic_endpoint_cb_t cb, void *user_data);

/**
 * @brief Iterate over all Quic endpoints. This is mainly used by net-shell
 * to show information about Quic endpoints in the system.
 *
 * @param cb Quic endpoint callback
 * @param user_data Caller specific data.
 */
void quic_endpoint_foreach(quic_endpoint_cb_t cb, void *user_data);

/**
 * @typedef quic_stream_cb_t
 * @brief Callback used while iterating over Quic streams
 *
 * @param stream A valid pointer on current Quic stream
 * @param user_data A valid pointer on some user data or NULL
 */
typedef void (*quic_stream_cb_t)(struct quic_stream *stream,
				 void *user_data);

/**
 * @brief Iterate over Quic context streams. This is mainly used by net-shell
 * to show information about Quic streams attached to a specific context.
 *
 * @param ctx Quic context
 * @param cb Quic stream callback
 * @param user_data Caller specific data.
 */
void quic_context_stream_foreach(struct quic_context *ctx,
				 quic_stream_cb_t cb, void *user_data);

/**
 * @brief Iterate over all Quic streams. This is mainly used by net-shell
 * to show information about Quic streams in the system.
 *
 * @param cb Quic stream callback
 * @param user_data Caller specific data.
 */
void quic_stream_foreach(quic_stream_cb_t cb, void *user_data);
int quic_prepare_rejected_early_data_replay(struct quic_endpoint *ep);
int quic_replay_rejected_early_data(struct quic_endpoint *ep);

/**
 * @brief Initiate a key update (RFC 9001 Section 6.1).
 *
 * Moves the send keys of the application level to the next generation and
 * flips the key phase bit on subsequently sent 1-RTT packets. The peer is
 * expected to follow to the same phase.
 *
 * @param ep Endpoint with a confirmed handshake.
 *
 * @retval 0 on success
 * @retval -ENOTCONN if the handshake is not confirmed or the application
 *         keys are not installed yet
 * @retval -EBUSY if no packet of the current key phase has been
 *         acknowledged yet (RFC 9001 Section 6.1)
 * @retval -EIO if deriving or installing the next keys failed
 */
int quic_endpoint_initiate_key_update(struct quic_endpoint *ep);

#if defined(CONFIG_NET_TEST)
/* Test-only function declarations */
struct quic_context *quic_get_context(int sock);
int quic_get_len(const uint8_t *buf, size_t buf_len, uint64_t *len);
int quic_put_len(uint8_t *buf, size_t buf_len, uint64_t len);
int quic_put_varint(uint8_t *buf, size_t buf_len, uint64_t val);
int quic_validate_frame_type(uint8_t frame_type, enum quic_secret_level level);
bool quic_early_data_is_armed(const struct quic_endpoint *ep);
enum quic_secret_level quic_stream_send_level(const struct quic_endpoint *ep);
int parse_encrypted_extensions(struct quic_tls_context *ctx,
			       const uint8_t *msg, size_t msg_len);
int parse_new_session_ticket(struct quic_tls_context *ctx,
			     const uint8_t *msg, size_t msg_len);
int quic_mark_rejected_early_data(struct quic_endpoint *ep);

bool quic_setup_initial_secrets(struct quic_endpoint *ep,
				const uint8_t *cid, size_t cid_len,
				uint8_t client_initial_secret[QUIC_HASH_SHA2_256_LEN],
				uint8_t server_initial_secret[QUIC_HASH_SHA2_256_LEN]);

int quic_hkdf_expand_label(const uint8_t *secret, size_t secret_len,
			   const uint8_t *label, size_t label_length,
			   uint8_t *okm, size_t okm_len);

int quic_hp_mask(psa_key_id_t hp_key_id, int cipher_algo,
		 const uint8_t *sample, uint8_t *mask);

int quic_decrypt_header(const uint8_t *packet, size_t packet_len,
			size_t pn_offset, psa_key_id_t hp_key_id,
			int cipher_algo, uint8_t *first_byte_out,
			uint32_t *packet_number_out, size_t *pn_length_out);

int quic_encrypt_header(uint8_t *packet, size_t packet_len,
			size_t pn_offset, size_t pn_length,
			psa_key_id_t hp_key_id, int cipher_algo);

bool quic_conn_init_setup(struct quic_endpoint *ep,
			  const uint8_t *cid, size_t cid_len);

void quic_construct_nonce(const uint8_t *iv, size_t iv_len,
			  uint64_t packet_number, uint8_t *nonce);

uint64_t quic_reconstruct_pn(uint32_t truncated_pn, size_t pn_nbits,
			     uint64_t largest_pn);

int quic_encrypt_payload(struct quic_pp_cipher *pp, uint64_t packet_number,
			 const uint8_t *header, size_t header_len,
			 const uint8_t *plaintext, size_t plaintext_len,
			 uint8_t *ciphertext, size_t ciphertext_size,
			 size_t *ciphertext_len);

int quic_decrypt_payload(struct quic_pp_cipher *pp, uint64_t packet_number,
			 const uint8_t *header, size_t header_len,
			 const uint8_t *ciphertext, size_t ciphertext_len,
			 uint8_t *plaintext, size_t plaintext_size,
			 size_t *plaintext_len);

int quic_flush_deferred_crypto(struct quic_endpoint *ep);
bool quic_recovery_tx_slot_available(struct quic_endpoint *ep,
				     enum quic_secret_level level);
void quic_crypto_context_destroy(struct quic_crypto_context *ctx);
void quic_endpoint_discard_keys(struct quic_endpoint *ep,
				enum quic_secret_level level);
void quic_endpoint_restart_idle_timer(struct quic_endpoint *ep);
int quic_send_packet(struct quic_endpoint *ep, enum quic_secret_level level,
		     const uint8_t *payload, size_t payload_len);
void quic_key_update_destroy(struct quic_key_update *ku);
bool quic_setup_ciphers_ex(struct quic_ciphers *ciphers,
			   psa_algorithm_t hash_alg,
			   int cipher_algo,
			   const uint8_t *secret,
			   size_t secret_len);
int quic_ku_next_secret(const struct quic_key_update *ku,
			const uint8_t *secret, uint8_t *next);
int quic_decrypt_packet(struct quic_endpoint *ep,
			const uint8_t *packet,
			size_t packet_len,
			size_t pn_offset,
			enum quic_packet_type ptype,
			uint8_t *plaintext,
			size_t plaintext_size,
			struct quic_decrypted_packet *result);
int quic_build_version_negotiation_packet(uint8_t *out,
					  size_t out_len,
					  const uint8_t *peer_scid,
					  uint8_t peer_scid_len,
					  const uint8_t *peer_dcid,
					  uint8_t peer_dcid_len);
void quic_endpoint_note_unvalidated_rx(struct quic_endpoint *ep, size_t bytes);
bool quic_endpoint_can_send_unvalidated(const struct quic_endpoint *ep, size_t bytes);
uint64_t quic_stream_local_rx_limit(const struct quic_endpoint *ep, int stream_type);
void quic_recovery_init(struct quic_endpoint *ep);
void quic_recovery_begin_shutdown(struct quic_endpoint *ep);
void quic_recovery_on_packet_sent(struct quic_endpoint *ep,
				  enum quic_secret_level level,
				  uint64_t pkt_num,
				  size_t sent_bytes,
				  bool ack_eliciting,
				  bool dplpmtud_probe,
				  uint16_t dplpmtud_probe_size);
void quic_recovery_on_ack_received(struct quic_endpoint *ep,
				   enum quic_secret_level level,
				   const struct quic_ack_range *ranges,
				   int range_count,
				   uint64_t ack_delay_us);
int quic_pto_probe(struct quic_endpoint *ep);
void quic_dplpmtud_refresh_state(struct quic_endpoint *ep);
void quic_dplpmtud_on_probe_acked(struct quic_endpoint *ep, uint16_t probe_size);
void quic_dplpmtud_on_probe_lost(struct quic_endpoint *ep, uint16_t probe_size);
/**
 * Advance the stream TX ACK frontier and compact @a tx_buf.
 *
 * Takes @a stream->tx_lock internally. Unit tests may call this directly.
 * Test setup that touches @a tx_buf, @a bytes_acked, or @a acked_ooo must
 * call k_mutex_init() on @a tx_lock, and must hold @a tx_lock when mutating
 * those fields outside this helper and the normal send path.
 */
void quic_stream_advance_tx_acked_for_stream(struct quic_stream *stream,
					     uint64_t acked_start,
					     uint64_t acked_end);
int handle_crypto_frame(struct quic_endpoint *ep,
			 enum quic_secret_level level,
			 const uint8_t *data,
			 size_t len,
			 size_t *consumed);
int send_client_certificate(struct quic_tls_context *ctx);
int quic_tls_client_start(struct quic_tls_context *ctx);
void quic_tls_free(struct quic_tls_context *ctx);
int parse_certificate(struct quic_tls_context *ctx,
		      const uint8_t *data, size_t len);
int parse_client_hello(struct quic_tls_context *ctx,
		       const uint8_t *data, size_t len,
		       const uint8_t *full_msg, size_t full_msg_len);
int parse_server_hello(struct quic_tls_context *ctx,
		       const uint8_t *msg, size_t msg_len);
void quic_rx_stream_closed(struct quic_endpoint *ep, struct quic_stream *stream);
void quic_rx_stream_follow(struct quic_endpoint *ep, struct quic_stream *stream);
int handle_crypto_level_packet(struct quic_endpoint *ep,
			       enum quic_secret_level level,
			       const uint8_t *payload,
			       size_t payload_len,
			       size_t total_packet_len,
			       bool *ack_only);
bool quic_handshake_payload_is_ack_eliciting(const uint8_t *payload, size_t len);
size_t quic_take_handshake_ack(struct quic_endpoint *ep, enum quic_secret_level level,
			       uint8_t *buf, size_t size);
int quic_tls_send_callback(void *user_data, enum quic_secret_level level,
			   const uint8_t *data, size_t len);
int quic_build_connection_close(uint8_t *frame, size_t frame_len,
				uint8_t type, uint64_t error_code,
				uint64_t frame_type, const char *reason);
void quic_close_frame_at_level(enum quic_secret_level level, uint8_t *type,
			       uint64_t *error_code, uint64_t *frame_type,
			       const char **reason);
size_t quic_close_levels(const struct quic_endpoint *ep,
			 enum quic_secret_level levels[QUIC_CLOSE_LEVELS_MAX]);
int quic_endpoint_send_close(struct quic_endpoint *ep, uint8_t type, uint64_t error_code,
			     uint64_t frame_type, const char *reason);
int quic_stream_recv(struct quic_stream *stream, uint8_t *buf,
		     size_t buf_len, int32_t timeout);
int tls_check_message_order(const struct quic_tls_context *ctx,
			    enum quic_secret_level level,
			    uint8_t msg_type);
int process_handshake_message(struct quic_tls_context *ctx,
			      uint8_t msg_type,
			      const uint8_t *msg, size_t msg_len,
			      const uint8_t *full_msg, size_t full_msg_len);
int quic_parse_long_header(struct quic_long_header_info *info,
			   uint8_t *data, size_t data_len);
int quic_stream_receive_data(struct quic_stream *stream,
			     uint64_t offset,
			     const uint8_t *data,
			     size_t len,
			     bool is_fin);
int quic_build_address_token(enum quic_address_token_type type,
			     const struct net_sockaddr *addr,
			     const uint8_t *orig_dcid,
			     uint8_t orig_dcid_len,
			     uint8_t *out, size_t out_len,
			     size_t *token_len);
int quic_validate_address_token(const struct net_sockaddr *addr,
				const uint8_t *token, size_t token_len,
				struct quic_token_validation *validation);
void quic_token_cache_clear(void);
uint64_t quic_token_now_sec(void);
bool quic_token_claim_nonce(const uint8_t *nonce, uint64_t expires_at_sec);

/* Snapshot of the reply budget consumed by the last payload parse, so tests
 * can observe the per-payload cap without reaching into the parser's stack.
 */
extern uint16_t quic_test_reply_budget_spent;

/* Final size of the last RESET_STREAM that was built */
extern uint64_t quic_test_reset_final_size;
extern uint64_t quic_test_reset_error_code;

/* Error code of the last CONNECTION_CLOSE sent for a CRYPTO frame */
extern uint64_t quic_test_crypto_close_code;
void quic_token_cache_store(const struct net_sockaddr *remote_addr,
			    const uint8_t *token, size_t token_len);
size_t quic_token_cache_take(const struct net_sockaddr *remote_addr,
			     uint8_t *token, size_t token_size);
int parse_peer_transport_params(struct quic_endpoint *ep);
int quic_client_handle_retry(struct quic_endpoint *ep,
			    const struct quic_long_header_info *info);
int process_long_header(struct quic_endpoint *ep,
			struct net_sockaddr *addr,
			net_socklen_t addrlen,
			struct quic_long_header_info *info,
			size_t datagram_len);
struct quic_stream *quic_find_stream(struct quic_context *ctx,
				     struct quic_endpoint *ep,
				     uint64_t stream_id);
void quic_stream_unref_deferred(struct quic_stream *stream);
extern struct k_work quic_stream_release_work;

/* Server session-ticket cache helpers (single-use / freshness). */
struct quic_server_ticket_entry;
int tls_server_ticket_cache_store(const uint8_t *ticket, size_t ticket_len,
				  const uint8_t *psk, size_t psk_len,
				  uint16_t cipher_suite, uint32_t ticket_lifetime,
				  uint32_t ticket_age_add, uint32_t max_early_data_size,
				  const char *alpn);
bool tls_server_ticket_cache_lookup(const uint8_t *ticket, size_t ticket_len,
				    struct quic_server_ticket_entry *match);
void tls_server_ticket_cache_consume(const uint8_t *ticket, size_t ticket_len);
bool tls_ticket_age_acceptable(uint64_t issued_at_ms, uint32_t ticket_age_add,
			       uint32_t obfuscated_ticket_age, uint64_t now_ms);
void quic_test_context_unref(struct quic_context *ctx);
void quic_test_stream_unref(struct quic_stream *stream);
void quic_test_streams_lock(bool lock);
void quic_connection_accept_enqueue(struct quic_endpoint *child_ep);
struct quic_stream *quic_get_stream(struct quic_context *conn);
void quic_release_orphan_client_endpoints(const struct net_sockaddr *remote_addr);
struct quic_endpoint *quic_test_endpoint_alloc(void);
void quic_test_endpoint_unref(struct quic_endpoint *ep);
void quic_test_check_idle_timeouts(void);
bool quic_ctx_queue_incoming_stream(struct quic_context *ctx, struct quic_stream *stream);
void quic_endpoint_notify_streams_closed(struct quic_endpoint *ep);
void quic_release_orphan_client_endpoints(const struct net_sockaddr *remote_addr);
struct quic_endpoint *quic_test_endpoint_alloc(void);
void quic_test_endpoint_unref(struct quic_endpoint *ep);
void quic_test_check_idle_timeouts(void);
void quic_test_stop_idle_timeout_checker(void);
bool quic_test_idle_timeout_checker_is_pending(void);
void quic_test_receive_data(int sock, struct quic_endpoint *ep_hint);
void quic_readvertise_flow_control(struct quic_endpoint *ep);

bool stream_seq_was_opened(const struct quic_stream_seq_set *set, uint64_t seq);
bool stream_seq_gaps_fit(const struct quic_stream_seq_set *set, uint64_t seq);
void stream_seq_mark_opened(struct quic_stream_seq_set *set, uint64_t seq);
void quic_endpoint_init_idle_timeout(struct quic_endpoint *ep);
void quic_endpoint_negotiate_idle_timeout(struct quic_endpoint *ep);
int64_t quic_endpoint_idle_timeout_ms(const struct quic_endpoint *ep);

#endif /* CONFIG_NET_TEST */
