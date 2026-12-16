#include "app.hh"

#include <cstdlib>

#include "serialize.hh"

// Minimal implementation of CefApp for the browser process.

MyApp::MyApp(Callbacks callbacks_) {
  this->callbacks = callbacks_;
  this->client = new MyClient(callbacks_);
}

// CefApp methods:
CefRefPtr<CefBrowserProcessHandler> MyApp::GetBrowserProcessHandler() {
  return this;
}
CefRefPtr<CefRenderProcessHandler> MyApp::GetRenderProcessHandler() {
  return this;
}

void add_switch(CefRefPtr<CefCommandLine> command_line, const CefString& name) {
  if (!command_line->HasSwitch(name)) {
    command_line->AppendSwitch(name);
  }
}

void MyApp::OnBeforeCommandLineProcessing(
    const CefString& process_type,
    CefRefPtr<CefCommandLine> command_line) {
#if defined(__linux__)
  // The zygote process model is Linux-only, so this workaround is too;
  // Windows/macOS don't fork a zygote and --no-zygote is a no-op there.
  // Browser-process-only (process_type is empty for the browser process).
  if (process_type.empty()) {
    // Work around Chromium's stack-guard-change-on-fork hardening
    // (crbug.com/1206626 / cef#3912): the zygote re-randomizes
    // __stack_chk_guard after fork, which requires every frame live across
    // content::RunZygote() to be built without stack canaries. Our hardened
    // cef_interface_execute_process frame is inherited by forked subprocesses
    // and stays on their stack, so on teardown its stale canary no longer
    // matches the re-randomized global and glibc aborts with "stack smashing
    // detected". Disabling the zygote removes the fork path entirely; safe
    // because we run with no_sandbox = true (--no-zygote on Linux requires
    // --no-sandbox).
    add_switch(command_line, "no-zygote");
  }
#endif

  command_line->AppendSwitchWithValue("autoplay-policy",
                                      "no-user-gesture-required");

  // can't disable extensions anymore due to:
  // "Check failed: extension_browser_client"
  // add_switch(command_line, "disable-extensions");
  add_switch(command_line, "disable-pdf-extension");

  // see CefSharp SetOffScreenRenderingBestPerformanceArgs
  add_switch(command_line, "disable-gpu");
  add_switch(command_line, "disable-gpu-compositing");
  add_switch(command_line, "enable-begin-frame-scheduling");
  add_switch(command_line, "disable-gpu-vsync");

  add_switch(command_line, "disable-renderer-accessibility");
  add_switch(command_line, "no-proxy-server");

  // opt-in: when CEF_DEVTOOLS_PORT is set, expose the Chromium DevTools
  // protocol over HTTP on that localhost port. Used in place of
  // ShowDevTools on Linux/macOS, where a native devtools window inside
  // our OSR + external_message_pump setup freezes on Aura/X11.
  // Off by default to avoid leaving an inspector port open to other
  // processes on the machine. Requires restart to take effect.
  if (const char* port = std::getenv("CEF_DEVTOOLS_PORT")) {
    if (port[0] != '\0') {
      command_line->AppendSwitchWithValue("remote-debugging-port", port);
      // Chromium 111+ rejects DevTools websocket connections whose Origin
      // doesn't match the listening host. External browsers (Chrome
      // visiting http://127.0.0.1:<port>/) get a blank inspector without
      // this opt-out.
      command_line->AppendSwitchWithValue("remote-allow-origins", "*");
    }
  }

  // Chromium appends --devtools-flags to the DevTools frontend URL; the
  // frontend's `panel` query param picks the initially selected main panel.
  command_line->AppendSwitchWithValue("devtools-flags", "panel=console");

  // force Chromium's Ozone backend to X11/XWayland;
  // Wayland support is unreliable.
  command_line->AppendSwitchWithValue("ozone-platform", "x11");

  // to make execute_javascript_on_frame work
  add_switch(command_line, "disable-site-isolation-trials");

  // Chromium 151+ shows a "Chromium Additional Terms of Service" modal on
  // first run in Linux builds (first_run_internal_linux.cc ShowEulaDialog,
  // gated in chrome_browser_main.cc on first_run::IsChromeFirstRun() and
  // master_prefs_->eula_required, which defaults to true on Linux). The game
  // needs no first-run flow: --no-first-run makes IsChromeFirstRun() false,
  // so the dialog is never shown, on any platform.
  add_switch(command_line, "no-first-run");

  // don't show popup for "Chromium Safe Storage" on mac
  add_switch(command_line, "use-mock-keychain");

  // fix "Error contacting kwalletd5" on linux
  command_line->AppendSwitchWithValue("password-store", "basic");

  // don't show up in media info on windows volume change popup
  std::string new_value("HardwareMediaKeyHandling");
  if (command_line->HasSwitch("disable-features")) {
    CefString old_value = command_line->GetSwitchValue("disable-features");
    new_value += ",";
    new_value += old_value;
  }
  command_line->AppendSwitchWithValue("disable-features", new_value);

  // add_switch(command_line, "disable-web-security");
  // add_switch(command_line, "ignore-certificate-errors");

  // opens new command prompts, one per cef process
  // add_switch(command_line, "enable-logging");

  // auto s = command_line->GetCommandLineString().ToString();
  // rust_debug(s.c_str());
}

void MyApp::OnRegisterCustomSchemes(CefRawPtr<CefSchemeRegistrar> registrar) {
  if (!registrar->AddCustomScheme("local", CEF_SCHEME_OPTION_STANDARD)) {
    rust_warn("AddCustomScheme local failed!");
  }
}

// CefBrowserProcessHandler methods:
void MyApp::OnContextInitialized() {
  if (callbacks.on_context_initialized) {
    callbacks.on_context_initialized(
        cef_interface_add_ref_client(this->client.get()));
  }
}

// CefRenderProcessHandler methods:
bool MyApp::OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                     CefRefPtr<CefFrame> frame,
                                     CefProcessId source_process,
                                     CefRefPtr<CefProcessMessage> message) {
  // this is called in the render sub-process

  auto message_name = message->GetName();

  if (message_name == "EvalJavascript") {
    CefRefPtr<CefListValue> args = message->GetArgumentList();

    uint64_t task_id = 0;
    args->GetBinary(0)->GetData(&task_id, sizeof(uint64_t), 0);
    auto script = args->GetString(1);
    auto script_url = args->GetString(2);
    auto start_line = args->GetInt(3);

    auto response_message = CefProcessMessage::Create("EvalJavascriptReturn");
    CefRefPtr<CefListValue> response_args = response_message->GetArgumentList();
    response_args->SetBinary(0, args->GetBinary(0));

    auto context = frame->GetV8Context();

    CefRefPtr<CefV8Exception> exception;
    CefRefPtr<CefV8Value> result;

    context->Enter();
    bool success =
        context->Eval(script, script_url, start_line, result, exception);
    context->Exit();

    FFIRustV8Response v8_response;
    if (success) {
      v8_response.success = true;
      v8_response.result = create_rust_v8_value(result.get());

    } else {
      rust_debug("js error");
      // TODO

      v8_response.success = false;
      v8_response.error = true;
    }

    auto serialized = serialize_v8_response(v8_response);
    response_args->SetBinary(1, serialized);

    frame->SendProcessMessage(source_process, response_message);

    return true;
  }

  return false;
}
