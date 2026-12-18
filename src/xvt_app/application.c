#include "xvt_app/application.h"

#include "aeron/compat/host.h"
#include "xvt_app/ios_screen.h"
#include "aeron/log.h"
#include "xvt_app/settings/settings.h"
#include "xvt_app/setup.h"
#include "xvt_app/touch_controls.h"
#include "xvt_app/ui.h"
#include "xvt_remaster/xvt_remaster.h"
#include "xvt_runtime/config/config.h"
#include "xvt_runtime/input/capture.h"
#include "xvt_runtime/input/input_bridge.h"
#include "xvt_runtime/input/controller_mapping.h"
#include "xvt_runtime/input/keyboard_mapping.h"
#include "xvt_runtime/runtime/port.h"
#include "xvt_runtime/snapshot/render_snapshot.h"
#include "xvt_runtime/storage/storage.h"
#include <SDL3/SDL.h>
#include <stdio.h>

static uint64_t XvtApplication_PresentationIntervalUs(void) {
	double rate = Aeron_PresentationRate();
	/* Aeron normally supplies the display rate, including its 60 Hz fallback. */
	if (!(rate >= 1.0 && rate <= 1000.0))
		rate = 60.0;
	return (uint64_t)(1000000.0 / rate + 0.5);
}

/* Each host frame, the connected models move to the front of the mapping's
 * list, which keeps it in the order of last use, and new gamepad models get
 * the shipped gamepad defaults. Only the configured models are saved, when
 * they change. While the settings menu is open, it adds the new gamepads in
 * its draft. */
typedef struct XvtDiscoveryKey {
	uint64_t options_generation, config_generation;
	uint32_t instance[AERON_CONTROLLER_MAX];
	AeronControllerKind kind[AERON_CONTROLLER_MAX];
} XvtDiscoveryKey;

/* What discovery reads: the connected controllers, the mapping's options and
 * the configuration. Discovery gives the same result while it is unchanged. */
static void XvtApplication_DiscoveryKey(const AeronInputSnapshot* input, XvtDiscoveryKey* key) {
	memset(key, 0, sizeof *key);
	key->options_generation = XvtControllerMapping_OptionsGeneration();
	key->config_generation = XvtConfig_Generation();
	for (int slot = 0; input && slot < AERON_CONTROLLER_MAX; ++slot)
		if (input->controllers[slot].connected) {
			key->instance[slot] = input->controllers[slot].instance_id;
			key->kind[slot] = input->controllers[slot].kind;
		}
}

static void XvtApplication_DiscoverControllers(const AeronInputSnapshot* input) {
	static char previous_error[512];
	static XvtControllerOptions candidate, configured;
	static XvtDiscoveryKey previous_key;
	static bool discovered;
	XvtDiscoveryKey key;
	AeronInputSnapshot filtered;
	const XvtSettings* settings = XvtConfig_Settings();
	if (!settings || XvtSettingsMenu_Open())
		return;
	/* The on-screen stick is a virtual gamepad. Discovery must not save it. */
	XvtTouchControls_Omit(&filtered, input);
	XvtApplication_DiscoveryKey(&filtered, &key);
	if (discovered && !memcmp(&key, &previous_key, sizeof key))
		return;
	candidate = *XvtControllerMapping_Options();
	XvtControllerOptions_MoveConnectedFirst(&candidate, &filtered);
	char error[512] = { 0 };
	bool ok = XvtControllerOptions_InitializeGamepads(
		&candidate, &XvtConfig_DefaultSettings()->gamepad_defaults, &filtered, error, sizeof error);
	if (!XvtControllerOptions_Equals(&candidate, XvtControllerMapping_Options())) {
		XvtControllerMapping_SetOptions(&candidate);
		configured = candidate;
		XvtControllerOptions_KeepConfigured(&configured);
		char save_error[512];
		if (!XvtControllerOptions_Equals(&configured, &settings->controller) &&
			!XvtConfig_SetController(&candidate, save_error, sizeof save_error)) {
			snprintf(error, sizeof error, "%s", save_error);
			ok = false;
		}
	}
	if (!ok && strcmp(previous_error, error))
		Aeron_LogWarn("xvt.input", "%s", error);
	snprintf(previous_error, sizeof previous_error, "%s", ok ? "" : error);
	/* An install or a save changes the key, so the next frame runs once
	 * more and finds nothing to do. */
	previous_key = key;
	discovered = true;
}

static int XvtApplication_FrameLoop(void) {
	while (!XvtPort_ShouldQuit()) {
		XvtIosScreen_Fill();
		int32_t delta_us = Aeron_BeginFrame();
		uint64_t wake_delay_us;
		uint64_t task_delay_us;
		if (XvtPort_ShouldQuit())
			break;
		const AeronInputSnapshot* input = Aeron_InputSnapshot();
		XvtApplication_DiscoverControllers(input);
		XvtTouchControls_Sync(input);
		bool menu_opened = XvtSettingsMenu_BeginFrame(input);
		int debug_key = XvtKeyboardMapping_Trigger(input, XVT_KEYBOARD_SHORTCUT_DEBUG);
		if (debug_key >= 0 && !XvtSettingsMenu_CapturesKeyboard()) {
			Aeron_DebugUiToggle();
			XvtInput_SuppressKey(debug_key);
		}
		XvtRemaster_BeginFrame(input);
		XvtPort_Tick(delta_us);
		menu_opened |= XvtSettingsMenu_ConsumeRuntimeRequest();
		if (XvtPort_ShouldQuit())
			break;
		XvtRemaster_Frame(delta_us);
		if (!XvtSettingsMenu_Open())
			XvtTouchControls_Draw();
		if (!menu_opened)
			XvtSettingsMenu_Frame(input, (float)delta_us / 1000000.0f);
		if (!Aeron_Present()) {
			Aeron_RequestFatalRendererError("frame presentation");
			break;
		}
		wake_delay_us = XvtApplication_PresentationIntervalUs();
		task_delay_us = XvtPort_NextWakeDelayUs();
		if (task_delay_us < wake_delay_us)
			wake_delay_us = task_delay_us;
		Aeron_WaitForNextFrame(wake_delay_us);
	}
	return XvtPort_GetExitCode();
}

int XvtApplication_Run(const XvtLaunchOptions* options) {
	AeronConfig config;
	XvtAppUi ui = { 0 };
	int exit_code = 1;
	char error[1024] = { 0 };
	if (options->check_installation) {
		char resource_root[XVT_PATH_CAPACITY];
		if (!XvtHostConfig_ResolveResourceRoot(options, resource_root, sizeof(resource_root))) {
			fprintf(stderr, "OpenXvT: cannot resolve application resources.\n");
			return 1;
		}
		AeronVfsConfig vfs_config = { .org_name = "TotallyOpen",
									  .app_name = "OpenXvT",
									  .resource_root = resource_root };
		AeronVfs* vfs = AeronVfs_Create(&vfs_config);
		XvtStorage_Bind(vfs);
		int success = vfs && (XvtSetup_Run(options, NULL, error, sizeof(error)) == XVT_SETUP_SUCCESS);
		if (!success)
			fprintf(stderr, "OpenXvT: %s\n", error);
		XvtConfig_Shutdown();
		XvtStorage_Bind(NULL);
		AeronVfs_Destroy(vfs);
		return success ? 0 : 1;
	}
	XvtHostConfig_InitAeron(options, &config);
	Aeron_LogInfo("xvt.app", "initializing OpenXvT %s host", OPENXVT_VERSION);
#ifdef SDL_PLATFORM_IOS
	/* The iOS window is not resizable, so SDL takes its orientation mask from
	 * the first window size, which is portrait. Naming all three orientations
	 * lets the scene follow the device on the Duo. */
	SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight Portrait");
#endif
	if (!Aeron_Init(&config)) {
		/* Aeron unwinds its own partial initialization; shutdown is idempotent. */
		Aeron_Shutdown();
		return 1;
	}
	XvtInput_SyncScreenKeyboard();
	XvtStorage_Bind(Aeron_GetVfs());
	XvtIosScreen_Fill();
	XvtSetupResult setup_result = XvtSetup_Run(options, &ui, error, sizeof error);
	if (setup_result != XVT_SETUP_SUCCESS) {
		if (setup_result == XVT_SETUP_CANCELLED)
			exit_code = 0;
		else
			Aeron_LogError("xvt.setup", "%s", error);
		goto cleanup;
	}
	XvtRenderSnapshot_Init();
	if (!XvtSettingsMenu_Init(&ui, error, sizeof error)) {
		Aeron_LogError("xvt.settings", "%s", error);
		goto cleanup;
	}
	XvtTouchControls_Init(&ui.font);
	if (!XvtRemaster_Init())
		goto cleanup;
	AeronWinmmCdAudioDesc cd = { Aeron_GetVfs(), AERON_VFS_ROOT_ASSET, "BalanceOfPower/MUSIC" };
	if (!AeronWinmm_ConfigureCdAudio(&cd)) {
		Aeron_LogError("xvt.setup", "Cannot configure installed CD music tracks");
		goto cleanup;
	}
	XvtPort_SetSkipIntro(options->skip_intro || XvtConfig_Settings()->skip_intro);
	if (XvtPort_Init()) {
		XvtIosScreen_Fill();
		Aeron_LogInfo("xvt.app", "host ready");
		exit_code = XvtApplication_FrameLoop();
	}
cleanup:
	XvtTouchControls_Shutdown();
	XvtSettingsMenu_FlushForExit();
	XvtSettingsMenu_Shutdown();
	XvtPort_Shutdown();
	XvtRemaster_Shutdown();
	XvtRenderSnapshot_Shutdown();
	XvtAppUi_Shutdown(&ui);
	if (XvtPort_GetExitCode())
		exit_code = XvtPort_GetExitCode();
	AeronWinmm_Shutdown();
	XvtConfig_Shutdown();
	XvtStorage_Bind(NULL);
	Aeron_Shutdown();
	Aeron_LogInfo("xvt.app", "host stopped (exit %d)", exit_code);
	return exit_code;
}
