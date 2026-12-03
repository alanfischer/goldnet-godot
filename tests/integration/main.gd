extends Node
## Bootstrap for goldnet integration cases. Run as:
##
##   godot --headless --path tests/integration -- --server --case ring_expiry
##   godot --headless --path tests/integration -- --client --case ring_expiry
##
## --carriage udp (the default) runs on GoldNetPeer, --carriage enet on ENetMultiplayerPeer.
## See run.sh, which orchestrates both halves and reports the verdict.

const PORT := 9978

var _is_server := false
var _case: RefCounted = null # a "res://test_case.gd" instance; see that file on class_name
var _case_name := ""
var _spawner: MultiplayerSpawner
var _connected := false
var _t := 0.0
var _wait_t := 0.0
var game_peer: MultiplayerPeer

## Seconds to wait for the two processes to find each other before giving up. Generous:
## a cold start on a loaded CI box is slower than it looks locally.
const CONNECT_TIMEOUT_S := 20.0


func _ready() -> void:
	var args := OS.get_cmdline_user_args()
	_is_server = args.has("--server")
	var ci := args.find("--case")
	if ci == -1 or ci + 1 >= args.size():
		_bail("missing --case <name>")
		return
	_case_name = args[ci + 1]

	# Multi-client cases get an index so a case can vary behavior per client. Cases that
	# don't need it ignore it; run.sh always passes it.
	var xi := args.find("--client-index")
	var client_index := int(args[xi + 1]) if xi != -1 and xi + 1 < args.size() else 0
	var ni := args.find("--clients")
	var launched_clients := int(args[ni + 1]) if ni != -1 and ni + 1 < args.size() else 1

	var path := "res://cases/case_%s.gd" % _case_name
	if not ResourceLoader.exists(path):
		_bail("no such case: %s (expected %s)" % [_case_name, path])
		return
	_case = (load(path) as GDScript).new()
	_case.main = self
	_case.client_index = client_index

	# goldnet must be installed BEFORE any synchronizer or spawner enters the tree.
	if not ClassDB.class_exists(&"GoldNetMultiplayer"):
		_bail("GoldNetMultiplayer missing — run ./build.sh first")
		return
	get_tree().set_multiplayer(ClassDB.instantiate(&"GoldNetMultiplayer"))

	var ki := args.find("--carriage")
	var carriage := args[ki + 1] if ki != -1 and ki + 1 < args.size() else "udp"
	var peer: MultiplayerPeer
	var err := OK
	if carriage == "enet":
		var enet := ENetMultiplayerPeer.new()
		err = enet.create_server(PORT, 8) if _is_server else enet.create_client("127.0.0.1", PORT)
		peer = enet
	else:
		var udp: MultiplayerPeer = ClassDB.instantiate(&"GoldNetPeer")
		err = udp.create_server(PORT, 8) if _is_server else udp.create_client("127.0.0.1", PORT)
		peer = udp
	if err != OK:
		_bail("peer setup failed: %s" % error_string(err))
		return
	game_peer = peer
	multiplayer.multiplayer_peer = peer

	_case.setup(_is_server)

	# Cross-check the case's stated requirement against what run.sh actually launched. The
	# `## @clients N` line run.sh greps lives in a comment, so a reworded docstring or a
	# different invocation path silently yields one client — and a multi-client case run
	# with one client passes while testing nothing. Fail instead. (After setup(), which is
	# where cases declare the requirement.)
	if launched_clients != _case.required_clients:
		_bail("case needs %d client(s) but %d were launched — check its `## @clients N` line"
			% [_case.required_clients, launched_clients])
		return

	# A stock MultiplayerSpawner; goldnet folds its spawns into the snapshot stream.
	_spawner = MultiplayerSpawner.new()
	_spawner.name = "Spawner"
	_spawner.spawn_path = ^".."
	_spawner.spawn_function = _case.make_entity
	add_child(_spawner)

	if _is_server:
		multiplayer.peer_connected.connect(func(_id: int): _connected = true)
	else:
		multiplayer.connected_to_server.connect(func():
			_connected = true
			_register_client_index.rpc_id(1, _case.client_index))
		multiplayer.connection_failed.connect(func(): _bail("connection failed"))
		multiplayer.server_disconnected.connect(func(): _bail("server disconnected"))

	CommandStream.mark(self, &"_case_command")
	CommandStream.mark(self, &"_case_raw")
	CommandStream.mark(self, &"_case_typed", {"n": {"type": TYPE_INT}, "f": {"type": TYPE_FLOAT},
			"b": {"type": TYPE_BOOL}, "v": {}})

	print("[%s] case=%s carriage=%s ready on udp:%d" % ["server" if _is_server else "client", _case_name,
			carriage, PORT])


## Spawn through the case's factory. Server-side only — the client reconstructs from the
## snapshot stream. Cases call this rather than touching the spawner directly.
func spawn(data: Variant) -> Node:
	return _spawner.spawn(data)


# --- peer index registry ---
#
# Peer ids are assigned by the transport and tell the server nothing about which client process
# it is talking to. Asymmetric multi-client cases ("hide this from client 0 only") need that
# mapping, so each client reports its --client-index on connect.

var _peer_index: Dictionary = {}  # peer id -> client index (server only)


@rpc("any_peer", "reliable")
func _register_client_index(idx: int) -> void:
	if not multiplayer.is_server():
		return
	_peer_index[multiplayer.get_remote_sender_id()] = idx


## Peer id for a client index, or 0 if that client hasn't registered yet. Server-side.
func peer_for_index(idx: int) -> int:
	for peer in _peer_index:
		if _peer_index[peer] == idx:
			return peer
	return 0


## How many clients have reported in. Cases wait on this before acting asymmetrically.
func registered_count() -> int:
	return _peer_index.size()


# --- command streams ---
#
# Three marked RPCs (see CommandStream): one taking an int and a String, one a lone
# PackedByteArray, and one a Dictionary whose field table declares an int, a float, a bool and an
# untyped field, so every field kind and both ways of declaring them are covered. Server-side they
# forward to the case.

const CommandStream = preload("res://addons/goldnet/command_stream.gd")


@rpc("any_peer", "call_remote", "reliable")
func _case_command(n: int, tag: String) -> void:
	_case.on_command(multiplayer.get_remote_sender_id(), [n, tag])


@rpc("any_peer", "call_remote", "reliable")
func _case_raw(bytes: PackedByteArray) -> void:
	_case.on_command(multiplayer.get_remote_sender_id(), [bytes])


@rpc("any_peer", "call_remote", "reliable")
func _case_typed(fields: Dictionary) -> void:
	_case.on_command(multiplayer.get_remote_sender_id(), [fields["n"], fields["f"], fields["b"], fields["v"]])


## Client → server: ask the case for its report.
@rpc("any_peer", "call_remote", "reliable")
func _case_ask() -> void:
	_case_report.rpc_id(multiplayer.get_remote_sender_id(), _case.report())


## Server → client, for a case to send back what it saw.
@rpc("authority", "call_remote", "reliable")
func _case_report(data: Variant) -> void:
	_case.on_report(data)


# --- messages ---
#
# Ordinary RPCs, which goldnet carries on its netchan (see case_messages). Each forwards to the
# case with the sender get_remote_sender_id() names.

@rpc("authority", "call_remote", "reliable")
func _case_msg_rel(n: int, tag: String) -> void:
	_case.on_message(multiplayer.get_remote_sender_id(), "rel", [n, tag])


@rpc("authority", "call_remote", "unreliable")
func _case_msg_unrel(n: int) -> void:
	_case.on_message(multiplayer.get_remote_sender_id(), "unrel", [n])


@rpc("authority", "call_local", "reliable")
func _case_msg_local(n: int) -> void:
	_case.on_message(multiplayer.get_remote_sender_id(), "local", [n])


@rpc("authority", "call_remote", "reliable")
func _case_msg_big(bytes: PackedByteArray) -> void:
	_case.on_message(multiplayer.get_remote_sender_id(), "big", [bytes])


@rpc("any_peer", "call_remote", "reliable")
func _case_msg_up(n: int, x: float) -> void:
	_case.on_message(multiplayer.get_remote_sender_id(), "up", [n, x])


@rpc("any_peer", "call_remote", "unreliable")
func _case_msg_up_unrel(n: int) -> void:
	_case.on_message(multiplayer.get_remote_sender_id(), "up_unrel", [n])


## On channel 1, which goldnet ignores: it rides the netchan like the rest.
@rpc("authority", "call_remote", "reliable", 1)
func _case_msg_side(n: int) -> void:
	_case.on_message(multiplayer.get_remote_sender_id(), "side", [n])


## The replicated entities this peer currently has, by name.
func entities() -> Dictionary:
	var out := {}
	for c in get_children():
		if c.name.begins_with("Ent"):
			out[String(c.name)] = c
	return out


func _process(delta: float) -> void:
	if _case == null:
		return

	if not _connected:
		# Neither half can do anything useful until the peers meet; failing here rather
		# than running the case against a dead link keeps the error honest.
		_wait_t += delta
		if _wait_t > CONNECT_TIMEOUT_S:
			_bail("timed out after %.0fs waiting for the peer to connect" % CONNECT_TIMEOUT_S)
		return

	_t += delta
	if _is_server:
		_case.server_step(_t)
		return

	_case.client_step(_t)

	if _case.is_done():
		_report()
	elif _t > _case.timeout_s:
		_case.fail("case timed out after %.1fs without finishing" % _case.timeout_s)
		_report()


## Print the verdict and exit. Exit code is the signal run.sh keys on; the printed lines
## are for a human reading a failure.
func _report() -> void:
	var fails: Array = _case.failures()
	for f in fails:
		print("  FAIL: %s" % f)
	if fails.is_empty():
		print("PASS %s (%d checks)" % [_case_name, _case.check_count()])
		get_tree().quit(0)
	else:
		print("FAIL %s (%d of %d checks failed)" % [_case_name, fails.size(), _case.check_count()])
		get_tree().quit(1)


func _bail(msg: String) -> void:
	push_error("[harness] %s" % msg)
	print("FAIL %s: %s" % [_case_name if _case_name else "?", msg])
	get_tree().quit(1)
