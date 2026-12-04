#pragma once

// GoldNetPeer — a MultiplayerPeer over raw UDP, for GoldNetMultiplayer. Sessions are goldnet's
// (goldnet/connection.h): a challenge, a connect carrying the wire version, accept or reject with a
// reason, keepalives and a timeout. Once connected, each packet is one datagram with nothing added,
// so a snapshot costs its own bytes plus UDP/IP and no more.
//
// Every packet is unreliable: GoldNetMultiplayer brings its own reliability (the netchan). Under a
// MultiplayerAPI that asks for reliable delivery, such as the stock SceneMultiplayer, it refuses.

#include "goldnet/connection.h"

#include <deque>
#include <string>

#include <godot_cpp/classes/multiplayer_peer.hpp>
#include <godot_cpp/classes/multiplayer_peer_extension.hpp>
#include <godot_cpp/classes/packet_peer_udp.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/string.hpp>

namespace godot {

class GoldNetPeer : public MultiplayerPeerExtension {
	GDCLASS(GoldNetPeer, MultiplayerPeerExtension)

public:
	struct Addr {
		String ip;
		int32_t port = 0;
		bool operator==(const Addr &p_other) const { return port == p_other.port && ip == p_other.ip; }
	};
	struct AddrHash {
		size_t operator()(const Addr &p_addr) const { return (size_t)p_addr.ip.hash() * 31u + (size_t)p_addr.port; }
	};

private:
	enum Mode {
		MODE_NONE,
		MODE_SERVER,
		MODE_CLIENT,
	};

	struct Packet {
		PackedByteArray data;
		int32_t from = 0;
	};

	struct ServerHost;
	struct ClientHost;

	Mode mode = MODE_NONE;
	Ref<PacketPeerUDP> udp;
	goldnet::Listener<Addr, AddrHash> listener;
	goldnet::Connector connector;
	ConnectionStatus status = CONNECTION_DISCONNECTED;
	int32_t target_peer = 0;
	TransferMode transfer_mode = TRANSFER_MODE_UNRELIABLE;
	int32_t transfer_channel = 0;
	bool refuse_new = false;
	uint32_t timeout_ms = goldnet::SESSION_TIMEOUT_MS;

	std::deque<Packet> incoming;
	Packet current; // the packet last read; its bytes must outlive _get_packet
	// Peers a game disconnected, to report on the next poll as ENet does.
	std::vector<int32_t> pending_disconnects;
	bool warned_reliable = false;
	String close_reason;

	int64_t bytes_sent = 0;
	int64_t bytes_received = 0;
	int64_t packets_sent = 0;
	int64_t packets_received = 0;

	uint32_t _now() const;
	void _send(const Addr *p_to, const uint8_t *p_data, size_t p_size);
	void _queue(int32_t p_from, const PackedByteArray *p_received, const uint8_t *p_data, size_t p_size);
	void _reset();

protected:
	static void _bind_methods();

public:
	// Server: listen on p_port, on every address unless p_bind_address names one.
	Error create_server(int32_t p_port, int32_t p_max_clients = 32, const String &p_bind_address = "*");
	// Client: connect to p_address (a name or an IP) on p_port. Connecting until the server answers;
	// see get_close_reason if it doesn't.
	Error create_client(const String &p_address, int32_t p_port);
	// Server: drop p_peer, telling it why. disconnect_peer is the same with no reason.
	void kick(int32_t p_peer, const String &p_reason);
	// Client: why the connection failed or ended, in words; empty while it hasn't.
	String get_close_reason() const { return close_reason; }
	// How long either end waits on silence before giving up on the other, in seconds.
	void set_timeout(double p_seconds);
	double get_timeout() const;
	// Running totals of what crossed the socket, handshake and keepalives included, UDP/IP headers
	// not: bytes_sent, bytes_received, packets_sent, packets_received.
	Dictionary get_totals() const;

	~GoldNetPeer();

	virtual Error _get_packet(const uint8_t **r_buffer, int32_t *r_buffer_size) override;
	virtual Error _put_packet(const uint8_t *p_buffer, int32_t p_buffer_size) override;
	virtual int32_t _get_available_packet_count() const override;
	virtual int32_t _get_max_packet_size() const override;
	virtual int32_t _get_packet_channel() const override;
	virtual TransferMode _get_packet_mode() const override;
	virtual void _set_transfer_channel(int32_t p_channel) override;
	virtual int32_t _get_transfer_channel() const override;
	virtual void _set_transfer_mode(TransferMode p_mode) override;
	virtual TransferMode _get_transfer_mode() const override;
	virtual void _set_target_peer(int32_t p_peer) override;
	virtual int32_t _get_packet_peer() const override;
	virtual bool _is_server() const override;
	virtual void _poll() override;
	virtual void _close() override;
	virtual void _disconnect_peer(int32_t p_peer, bool p_force) override;
	virtual int32_t _get_unique_id() const override;
	virtual void _set_refuse_new_connections(bool p_enable) override;
	virtual bool _is_refusing_new_connections() const override;
	virtual bool _is_server_relay_supported() const override;
	virtual ConnectionStatus _get_connection_status() const override;
};

} // namespace godot
