#include "goldnet_peer.h"

#include <cstring>

#include <godot_cpp/classes/ip.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

using namespace godot;

static String refusal_text(goldnet::Refusal p_why, uint8_t p_server_version, const std::string &p_text) {
	switch (p_why) {
		case goldnet::Refusal::NO_ANSWER:
			return "No answer from the server.";
		case goldnet::Refusal::FULL:
			return "The server is full.";
		case goldnet::Refusal::VERSION:
			return vformat("The server runs network protocol version %d; this build runs %d.", p_server_version,
					goldnet::WIRE_VERSION);
		case goldnet::Refusal::REFUSED:
			return "The server isn't taking new connections.";
		case goldnet::Refusal::REJECTED:
		default:
			return p_text.empty() ? String("The server turned the connection down.") : String::utf8(p_text.c_str());
	}
}

struct GoldNetPeer::ServerHost {
	GoldNetPeer *p;
	bool defer = false; // a disconnect the game asked for: reported on the next poll, as ENet does
	const PackedByteArray *received = nullptr;

	void send(const Addr &p_to, const uint8_t *p_data, size_t p_size) { p->_send(&p_to, p_data, p_size); }
	std::string admit(const Addr &, const uint8_t *, size_t) { return std::string(); }
	void connected(int32_t p_peer, const Addr &) { p->emit_signal("peer_connected", p_peer); }
	void data(int32_t p_peer, const uint8_t *p_data, size_t p_size) { p->_queue(p_peer, received, p_data, p_size); }
	void disconnected(int32_t p_peer, goldnet::Ending, const std::string &) {
		if (defer) {
			p->pending_disconnects.push_back(p_peer);
		} else {
			p->emit_signal("peer_disconnected", p_peer);
		}
	}
};

struct GoldNetPeer::ClientHost {
	GoldNetPeer *p;
	const PackedByteArray *received = nullptr;

	void send(const uint8_t *p_data, size_t p_size) { p->_send(nullptr, p_data, p_size); }
	void connected(int32_t) {
		p->status = CONNECTION_CONNECTED;
		p->emit_signal("peer_connected", 1);
	}
	void failed(goldnet::Refusal p_why, uint8_t p_server_version, const std::string &p_text) {
		p->close_reason = refusal_text(p_why, p_server_version, p_text);
		p->_reset();
	}
	void data(const uint8_t *p_data, size_t p_size) { p->_queue(1, received, p_data, p_size); }
	void disconnected(goldnet::Ending p_how, const std::string &p_text) {
		if (p_how == goldnet::Ending::TIMED_OUT) {
			p->close_reason = "The connection timed out.";
		} else {
			p->close_reason = p_text.empty() ? String("The server closed the connection.") : String::utf8(p_text.c_str());
		}
		p->emit_signal("peer_disconnected", 1);
		p->_reset();
	}
};

uint32_t GoldNetPeer::_now() const {
	return (uint32_t)Time::get_singleton()->get_ticks_msec();
}

// p_to null: the client's socket, connected to its server.
void GoldNetPeer::_send(const Addr *p_to, const uint8_t *p_data, size_t p_size) {
	if (udp.is_null()) {
		return;
	}
	PackedByteArray b;
	b.resize((int64_t)p_size);
	memcpy(b.ptrw(), p_data, p_size);
	if (p_to) {
		udp->set_dest_address(p_to->ip, p_to->port);
	}
	udp->put_packet(b);
	bytes_sent += (int64_t)p_size;
	packets_sent++;
}

// A data packet is the whole datagram it arrived in, so it shares that buffer rather than copying it.
void GoldNetPeer::_queue(int32_t p_from, const PackedByteArray *p_received, const uint8_t *p_data, size_t p_size) {
	Packet pk;
	if (p_received && p_received->ptr() == p_data && (size_t)p_received->size() == p_size) {
		pk.data = *p_received;
	} else {
		pk.data.resize((int64_t)p_size);
		memcpy(pk.data.ptrw(), p_data, p_size);
	}
	pk.from = p_from;
	incoming.push_back(std::move(pk));
}

void GoldNetPeer::_reset() {
	if (udp.is_valid()) {
		udp->close();
		udp.unref();
	}
	mode = MODE_NONE;
	status = CONNECTION_DISCONNECTED;
	incoming.clear();
	pending_disconnects.clear();
	refuse_new = false;
}

Error GoldNetPeer::create_server(int32_t p_port, int32_t p_max_clients, const String &p_bind_address) {
	ERR_FAIL_COND_V_MSG(mode != MODE_NONE, ERR_ALREADY_IN_USE, "The GoldNetPeer is already in use.");
	udp.instantiate();
	const Error err = udp->bind(p_port, p_bind_address);
	if (err != OK) {
		udp.unref();
		return err;
	}
	listener = goldnet::Listener<Addr, AddrHash>();
	listener.set_max_peers(p_max_clients);
	listener.set_timeout_ms(timeout_ms);
	listener.set_refuse_new(refuse_new);
	mode = MODE_SERVER;
	status = CONNECTION_CONNECTED;
	close_reason = String();
	return OK;
}

Error GoldNetPeer::create_client(const String &p_address, int32_t p_port) {
	ERR_FAIL_COND_V_MSG(mode != MODE_NONE, ERR_ALREADY_IN_USE, "The GoldNetPeer is already in use.");
	String ip = p_address;
	if (!ip.is_valid_ip_address()) {
		ip = IP::get_singleton()->resolve_hostname(p_address);
		if (ip.is_empty()) {
			return ERR_CANT_RESOLVE;
		}
	}
	udp.instantiate();
	const Error err = udp->connect_to_host(ip, p_port);
	if (err != OK) {
		udp.unref();
		return err;
	}
	connector = goldnet::Connector();
	connector.set_timeout_ms(timeout_ms);
	mode = MODE_CLIENT;
	status = CONNECTION_CONNECTING;
	close_reason = String();
	ClientHost h{ this };
	connector.start(h, _now());
	return OK;
}

void GoldNetPeer::kick(int32_t p_peer, const String &p_reason) {
	ERR_FAIL_COND_MSG(mode != MODE_SERVER, "Only a server can kick a peer.");
	ServerHost h{ this, true };
	listener.disconnect(p_peer, std::string(p_reason.utf8().get_data()), h);
}

void GoldNetPeer::set_timeout(double p_seconds) {
	timeout_ms = (uint32_t)MAX(p_seconds * 1000.0, 1.0);
	listener.set_timeout_ms(timeout_ms);
	connector.set_timeout_ms(timeout_ms);
}

double GoldNetPeer::get_timeout() const {
	return (double)timeout_ms / 1000.0;
}

Dictionary GoldNetPeer::get_totals() const {
	Dictionary d;
	d["bytes_sent"] = bytes_sent;
	d["bytes_received"] = bytes_received;
	d["packets_sent"] = packets_sent;
	d["packets_received"] = packets_received;
	return d;
}

GoldNetPeer::~GoldNetPeer() {
	_close();
}

void GoldNetPeer::_poll() {
	if (mode == MODE_NONE) {
		return;
	}
	if (!pending_disconnects.empty()) {
		const std::vector<int32_t> ids = pending_disconnects;
		pending_disconnects.clear();
		for (int32_t id : ids) {
			emit_signal("peer_disconnected", id);
		}
		if (mode == MODE_CLIENT) {
			_reset(); // the game left the server
			return;
		}
	}
	const Ref<PacketPeerUDP> u = udp;
	while (mode != MODE_NONE && udp == u && u->get_available_packet_count() > 0) {
		const PackedByteArray b = u->get_packet();
		bytes_received += b.size();
		packets_received++;
		if (mode == MODE_SERVER) {
			const Addr from{ u->get_packet_ip(), u->get_packet_port() };
			ServerHost h{ this };
			h.received = &b;
			listener.receive(from, b.ptr(), (size_t)b.size(), h, _now());
		} else {
			ClientHost h{ this };
			h.received = &b;
			connector.receive(b.ptr(), (size_t)b.size(), h, _now());
		}
	}
	if (mode == MODE_SERVER) {
		ServerHost h{ this };
		listener.update(h, _now());
	} else if (mode == MODE_CLIENT) {
		ClientHost h{ this };
		connector.update(h, _now());
	}
}

void GoldNetPeer::_close() {
	if (mode == MODE_SERVER) {
		ServerHost h{ this, true };
		listener.close(std::string(), h);
	} else if (mode == MODE_CLIENT) {
		ClientHost h{ this };
		connector.disconnect(h);
	}
	_reset();
}

void GoldNetPeer::_disconnect_peer(int32_t p_peer, bool) {
	if (mode == MODE_SERVER) {
		ServerHost h{ this, true };
		listener.disconnect(p_peer, std::string(), h);
	} else if (mode == MODE_CLIENT && p_peer == 1 && status == CONNECTION_CONNECTED) {
		ClientHost h{ this };
		connector.disconnect(h);
		pending_disconnects.push_back(1);
	}
}

Error GoldNetPeer::_put_packet(const uint8_t *p_buffer, int32_t p_buffer_size) {
	ERR_FAIL_COND_V_MSG(mode == MODE_NONE || status != CONNECTION_CONNECTED, ERR_UNCONFIGURED,
			"The GoldNetPeer isn't connected.");
	if (transfer_mode == TRANSFER_MODE_RELIABLE) {
		if (!warned_reliable) {
			warned_reliable = true;
			UtilityFunctions::push_error("GoldNetPeer sends unreliable datagrams only: use it with GoldNetMultiplayer, "
					"which brings its own reliability.");
		}
		return ERR_UNAVAILABLE;
	}
	const uint32_t now = _now();
	if (mode == MODE_CLIENT) {
		ClientHost h{ this };
		connector.send(p_buffer, (size_t)p_buffer_size, h, now);
		return OK;
	}
	ServerHost h{ this };
	if (target_peer > 0) {
		ERR_FAIL_COND_V_MSG(!listener.has(target_peer), ERR_INVALID_PARAMETER, vformat("Invalid target peer: %d", target_peer));
		listener.send(target_peer, p_buffer, (size_t)p_buffer_size, h, now);
		return OK;
	}
	for (int32_t peer : listener.peers()) {
		if (target_peer < 0 && peer == -target_peer) {
			continue;
		}
		listener.send(peer, p_buffer, (size_t)p_buffer_size, h, now);
	}
	return OK;
}

Error GoldNetPeer::_get_packet(const uint8_t **r_buffer, int32_t *r_buffer_size) {
	ERR_FAIL_COND_V_MSG(incoming.empty(), ERR_UNAVAILABLE, "No incoming packets available.");
	current = std::move(incoming.front());
	incoming.pop_front();
	*r_buffer = current.data.ptr();
	*r_buffer_size = (int32_t)current.data.size();
	return OK;
}

int32_t GoldNetPeer::_get_available_packet_count() const {
	return (int32_t)incoming.size();
}

int32_t GoldNetPeer::_get_max_packet_size() const {
	return 65507; // the most a UDP datagram carries over IPv4
}

int32_t GoldNetPeer::_get_packet_channel() const {
	return 0;
}

MultiplayerPeer::TransferMode GoldNetPeer::_get_packet_mode() const {
	return TRANSFER_MODE_UNRELIABLE;
}

void GoldNetPeer::_set_transfer_channel(int32_t p_channel) {
	transfer_channel = p_channel;
}

int32_t GoldNetPeer::_get_transfer_channel() const {
	return transfer_channel;
}

void GoldNetPeer::_set_transfer_mode(TransferMode p_mode) {
	transfer_mode = p_mode;
}

MultiplayerPeer::TransferMode GoldNetPeer::_get_transfer_mode() const {
	return transfer_mode;
}

void GoldNetPeer::_set_target_peer(int32_t p_peer) {
	target_peer = p_peer;
}

int32_t GoldNetPeer::_get_packet_peer() const {
	return incoming.empty() ? 0 : incoming.front().from;
}

bool GoldNetPeer::_is_server() const {
	return mode == MODE_SERVER;
}

int32_t GoldNetPeer::_get_unique_id() const {
	if (mode == MODE_SERVER) {
		return 1;
	}
	return mode == MODE_CLIENT ? connector.peer_id() : 0;
}

void GoldNetPeer::_set_refuse_new_connections(bool p_enable) {
	refuse_new = p_enable;
	listener.set_refuse_new(p_enable);
}

bool GoldNetPeer::_is_refusing_new_connections() const {
	return refuse_new;
}

bool GoldNetPeer::_is_server_relay_supported() const {
	return false;
}

MultiplayerPeer::ConnectionStatus GoldNetPeer::_get_connection_status() const {
	return status;
}

void GoldNetPeer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("create_server", "port", "max_clients", "bind_address"), &GoldNetPeer::create_server,
			DEFVAL(32), DEFVAL("*"));
	ClassDB::bind_method(D_METHOD("create_client", "address", "port"), &GoldNetPeer::create_client);
	ClassDB::bind_method(D_METHOD("kick", "peer", "reason"), &GoldNetPeer::kick);
	ClassDB::bind_method(D_METHOD("get_close_reason"), &GoldNetPeer::get_close_reason);
	ClassDB::bind_method(D_METHOD("set_timeout", "seconds"), &GoldNetPeer::set_timeout);
	ClassDB::bind_method(D_METHOD("get_timeout"), &GoldNetPeer::get_timeout);
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "timeout"), "set_timeout", "get_timeout");
	ClassDB::bind_method(D_METHOD("get_totals"), &GoldNetPeer::get_totals);
}
