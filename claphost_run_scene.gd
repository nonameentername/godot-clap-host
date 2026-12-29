extends SceneTree

var plugin: AudioPluginHostInstance
var passed: bool = false
var uri_configured: bool = false
var frames_waited: int = 0
var test_plugin_uri: String = ""


func _resolve_test_plugin_uri() -> String:
	var env_uri := OS.get_environment("CLAP_TEST_PLUGIN")
	if not env_uri.is_empty():
		return env_uri

	if not OS.get_environment("CLAP_PATH").is_empty():
		return "clap://com.nonameentername.simple_plugin"

	var base_dir := ProjectSettings.globalize_path("res://")
	var candidates := [
		base_dir.path_join("build/linux/debug/tests/simple_plugin.clap"),
		base_dir.path_join("build/windows/debug/tests/simple_plugin.clap"),
		base_dir.path_join("build/macos/debug/tests/simple_plugin.clap"),
		base_dir.path_join("build/dev/tests/simple_plugin.clap"),
	]
	for path in candidates:
		if FileAccess.file_exists(path):
			return path + "#com.nonameentername.simple_plugin"
	return ""


func _init():
	var main_scene = preload("res://main.tscn")
	AudioPluginHostServer.layout_changed.connect(_on_layout_changed)
	AudioPluginHostServer.plugin_ready.connect(_on_ready)
	change_scene_to_packed(main_scene)


func _configure_test_plugin():
	if uri_configured:
		return
	uri_configured = true

	var backends := AudioPluginHostServer.get_backends()
	print("Backends: ", backends)
	assert(backends.has("clap"), "Expected clap backend to be auto-discovered")
	assert(
		AudioPluginHostServer.get_backend_display_name("clap") == "CLAP",
		"Expected CLAP display name"
	)

	test_plugin_uri = _resolve_test_plugin_uri()
	assert(not test_plugin_uri.is_empty(), "Could not locate simple_plugin.clap for testing")
	print("Testing CLAP plugin: ", test_plugin_uri)
	assert(
		AudioPluginHostServer.get_plugin_format(test_plugin_uri) == "clap",
		"Expected clap format for test plugin"
	)
	assert(
		AudioPluginHostServer.get_plugin_name(test_plugin_uri) == "Simple CLAP Synth",
		"Expected Simple CLAP Synth name"
	)

	AudioPluginHostServer.set_uri(0, test_plugin_uri)


func _process(_delta: float) -> bool:
	frames_waited += 1

	if passed:
		return true

	if not uri_configured and AudioPluginHostServer.get_backends().size() > 0:
		_configure_test_plugin()

	if frames_waited > 120:
		push_error("Timed out waiting for plugin_ready")
		quit(1)
		return true

	return false


func _on_layout_changed():
	print("layout_changed")
	if not uri_configured and AudioPluginHostServer.get_backends().size() > 0:
		_configure_test_plugin()


func _on_ready(instance_name: String):
	if passed or instance_name != "Main":
		return
	print("plugin_ready: ", instance_name)

	plugin = AudioPluginHostServer.get_instance("Main")
	assert(plugin != null, "Expected Main instance")
	assert(plugin.get_format() == "clap", "Expected clap format on instance")
	assert(plugin.get_output_channel_count() == 2, "Expected 2 output channels")
	assert(plugin.get_input_midi_count() == 1, "Expected 1 MIDI input")

	var in_params := plugin.get_input_parameters()
	print("Input params: ", in_params.size())
	assert(in_params.size() == 1, "Expected 1 input parameter (Gain)")
	var gain_param: AudioPluginHostParameter = in_params[0]
	assert(gain_param.symbol == "gain" and is_equal_approx(gain_param.default_value, 0.25))

	plugin.set_input_parameter(0, 0.5)
	assert(is_equal_approx(plugin.get_input_parameter(0), 0.5), "Expected updated gain 0.5")

	# Allow audio thread to apply the queued parameter event before saving state
	OS.delay_msec(50)
	var saved_state: PackedByteArray = plugin.get_state()
	assert(saved_state.size() > 0, "Expected non-empty CLAP plugin state")

	plugin.set_input_parameter(0, 0.1)
	assert(is_equal_approx(plugin.get_input_parameter(0), 0.1), "Expected gain 0.1 before restore")

	assert(plugin.set_state(saved_state), "Expected set_state() to succeed")
	assert(
		is_equal_approx(plugin.get_input_parameter(0), 0.5),
		"Expected restored gain 0.5 after set_state()"
	)

	assert(not plugin.has_ui(), "Simple CLAP test plugin should not report a GUI")

	plugin.note_on(0, 0, 64, 64)
	plugin.note_off(0, 0, 64)

	print("it works!")
	passed = true
	quit(0)
