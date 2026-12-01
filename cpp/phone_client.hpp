#pragma once

#include <charconv>
#include <string_view>

/// Serialized web client. Paths, tokens and timing come from the active device model.
class PhoneClient {
public:
    /// Read only existing phone contacts and calllog names on the serialized idle worker.
    bool syncDirectory() {
        std::lock_guard<std::mutex> guard(mutex_);
        const PrDeviceProfile& profile = activeDeviceProfile();
        if ((profile.capabilities & PR_CAP_DIRECTORY) == 0) return false;
        if (g_offline || !diagnosticSnapshot().authenticated) return false;
        LOGI("DIRECTORY_SYNC_BEGIN");
        std::map<string, string> local, history;
        string head, body;
        const auto read = [&](const char* path, bool fromHistory, std::map<string, string>& names) {
            if (!request("GET", string(path) + "?now=" + std::to_string(GetTickCount64()), "", head, body, true)) return false;
            if (loginPage(body) || head.find(" 401 ") != string::npos || head.find(" 403 ") != string::npos) {
                diagnosticUpdate([](DiagnosticSnapshot& state) { state.authenticated = false; });
                return false;
            }
            return head.find(" 200 ") != string::npos && parseDirectoryXml(body, fromHistory, names);
        };
        // Commit neither source if a read fails; a login page or broken response must not erase names.
        if (!read(profile.contacts_path, false, local) || !read(profile.calllog_path, true, history)) {
            LOGW("%s", requestDeferred_ ? "DIRECTORY_SYNC_DEFERRED" : "DIRECTORY_SYNC_FAILED");
            return false;
        }
        for (const auto& item : local) history[item.first] = item.second;
        const bool saved = g_directory.replacePhone(history);
        LOGI("DIRECTORY_SYNC_OK contacts=%zu history=%zu total=%zu", local.size(), history.size() - local.size(), history.size());
        if (!saved) LOGW("DIRECTORY_CACHE_FAILED");
        return true;
    }

    /// Configure only the supported network-recording profile after an explicit plan confirmation.
    PhoneSetupResult configurePhone(bool apply, const string& expectedPlan, const string& restorePath = "");
    /// Authenticate and verify a protected page; optional idle-only reads yield to incoming calls.
    bool login(bool idleOnly = false) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (g_offline) { LOGI("AUTH_SKIPPED offline=true"); return false; }
        if (std::strcmp(prText(activeDeviceProfile().auth_scheme), "fanvil-nonce-md5") != 0) return authFailure("DEVICE_MODEL_UNSUPPORTED");
        readyObserved_ = 0;
        if (phoneAddress().empty()) return authFailure("PHONE_ADDRESS_UNRESOLVED");
        if (g_cfg.phoneAddressMode == "dhcp" && !phonePaired()) {
            PhoneSubnet subnet;
            const bool local = phoneSubnet(phoneAddress(), subnet);
            LOGI("PHONE_INITIAL_ROUTE on_link=%d", local);
            if (local && !verifyPhoneMac(phoneAddress())) return authFailure("PHONE_IDENTITY_MISMATCH");
        }
        if (g_cfg.secretError) return authFailure("CREDENTIAL_DECRYPT_FAILED");
        loadCookie();
        // Reuse the saved session first: a fresh challenge on every launch exhausts the phone's small session table.
        if (!cookie_.empty()) {
            string head, body;
            const bool valid = request("GET", activeDeviceProfile().record_page, "", head, body, idleOnly) && protectedPage(head, body);
            if (valid) notePhonePage(body);
            LOGI("AUTH_CACHE_PROBE valid=%d", valid);
            if (valid) { rememberRecordState(body); saveCookie(); return authSuccess("AUTH_CACHE_VALID"); }
            if (idleOnly && requestDeferred_) return false;
        }
        // Retain recording-page evidence if a later login retry gets an empty challenge.
        const char* recordPageFailure = "";
        // One whole challenge. Returns null on success, otherwise the failure code the retry loop may recover from.
        const auto tryLogin = [&](bool allowCache) -> const char* {
            string head, body;
            if (!request("GET", "/", "", head, body, idleOnly)) return "PHONE_UNREACHABLE";
            notePhonePage(body);
            if (std::strcmp(prText(activeDeviceProfile().auth_scheme), "fanvil-nonce-md5") != 0) return "DEVICE_MODEL_UNSUPPORTED";
            if (head.find("503") != string::npos) return "PHONE_BUSY";
            const string cookieName = string(activeDeviceProfile().cookie_name) + "=";
            string sessionCookie = headerValue(head, "Set-Cookie");
            const size_t auth = sessionCookie.find(cookieName);
            if (auth == string::npos) sessionCookie.clear();
            else { sessionCookie = sessionCookie.substr(auth + cookieName.size()); sessionCookie = sessionCookie.substr(0, sessionCookie.find(';')); }
            if (!sessionCookie.empty()) cookie_ = sessionCookie;
            if (!request("GET", string(activeDeviceProfile().nonce_path) + "?now=" + std::to_string(GetTickCount64()), "", head, body, idleOnly)) return "AUTH_NONCE_FAILED";
            if (head.find("503") != string::npos) return "PHONE_BUSY";
            if (loginPage(body)) return "AUTH_NONCE_FAILED";
            const string nonceBody = trim(body);
            string nonce;
            const size_t newline = nonceBody.find_first_of("\r\n");
            for (char value : nonceBody.substr(0, newline)) if (isxdigit(static_cast<unsigned char>(value))) nonce += value;
            if (nonce.size() > 128) return "AUTH_NONCE_FAILED";
            LOGI("AUTH_CHALLENGE session_cookie_present=%d nonce_length=%zu", !sessionCookie.empty(), nonce.size());
            if (nonce.size() < 8) {
                // A successful request must enter the cache-validation branch. The previous
                // implementation tested !request(), then cleared an otherwise valid cookie.
                if (allowCache && !cookie_.empty() && request("GET", activeDeviceProfile().record_page, "", head, body, idleOnly) && protectedPage(head, body)) {
                    rememberRecordState(body); saveCookie(); authSuccess("AUTH_CACHE_VALID"); return nullptr;
                }
                return "AUTH_SESSION_INVALID";
            }
            cookie_ = nonce;
            const string digest = Md5::hex(g_cfg.phoneUser + ":" + g_cfg.phonePass + ":" + nonce);
            const PrDeviceProfile& profile = activeDeviceProfile();
            const string form = "encoded=" + urlEncode(g_cfg.phoneUser + ":" + digest) + "&CurLanguage=" + profile.login_language + "&ReturnPage=" + profile.return_page;
            if (!request("POST", "/", form, head, body, idleOnly)) return "AUTH_POST_FAILED";
            if (head.find("503") != string::npos) return "PHONE_BUSY";
            if (loginPage(body) || head.find("200") == string::npos) return "AUTH_REJECTED";
            if (!sessionCookie.empty()) cookie_ = sessionCookie;
            if (!request("GET", activeDeviceProfile().record_page, "", head, body, idleOnly) || !protectedPage(head, body)) {
                if (responseStatus(head) == 404) recordPageFailure = "AUTH_RECORD_PAGE_NOT_FOUND";
                else if (!recordPageFailure[0]) recordPageFailure = "AUTH_RECORD_PAGE_UNAVAILABLE";
                return "AUTH_VERIFY_FAILED";
            }
            notePhonePage(body);
            rememberRecordState(body);
            saveCookie();
            authSuccess("AUTH_VERIFIED");
            return nullptr;
        };

        const char* failure = nullptr;
        for (int attempt = 1; attempt <= 3; ++attempt) {
            failure = tryLogin(attempt == 1);
            if (!failure) { if (attempt > 1) LOGI("AUTH_RECOVERED attempt=%d", attempt); return true; }
            // Yielding to an incoming call is not an authentication failure.
            if (idleOnly && requestDeferred_) return false;
            const bool retryable = !strcmp(failure, "AUTH_NONCE_FAILED") || !strcmp(failure, "AUTH_SESSION_INVALID") ||
                                   !strcmp(failure, "AUTH_REJECTED") || !strcmp(failure, "AUTH_VERIFY_FAILED");
            if (!retryable || attempt == 3) break;
            // Another phone page may hold the device's single session: drop the cache and start a fresh challenge.
            const int backoff = activeDeviceProfile().auth_backoff_ms * attempt;
            if (idleOnly) LOGI("AUTH_RETRY code=%s attempt=%d backoff_ms=%d", failure, attempt, backoff);
            else LOGW("AUTH_RETRY code=%s attempt=%d backoff_ms=%d", failure, attempt, backoff);
            cookie_.clear();
            Sleep(backoff);
        }
        return authFailure(failure ? failure : "AUTH_SESSION_INVALID", idleOnly, recordPageFailure);
    }

    /// Send a single Start action and wait only for local RTP evidence, never extra HTTP polling.
    bool startRecord() {
        std::lock_guard<std::mutex> guard(mutex_);
        const PrDeviceProfile& profile = activeDeviceProfile();
        if (g_offline) return operationFailure("OFFLINE_MODE");
        if ((profile.capabilities & PR_CAP_WEB_API) == 0) return operationFailure("DEVICE_MODEL_UNSUPPORTED");
        string head, body;
        // Reuse a recent idle observation from login/health; querying again here costs
        // another device quiet interval before Start can be sent.
        const bool recentReady = readyObserved_ && GetTickCount64() - readyObserved_ <= static_cast<ULONGLONG>(profile.ready_remember_ms);
        const int state = recentReady ? profile.ready_state : recordState();
        LOGI("START_GUARD record_status=%d recent_ready=%d", state, recentReady);
        if (state < 0) return operationFailure(stale_ ? "AUTH_EXPIRED" : "PHONE_STATE_UNAVAILABLE");
        if (state != profile.ready_state) {
            LOGW("START_STALE_STATE record_status=%d reset_once=true", state);
            if (!action("Stop", head, body)) return operationFailure("STALE_STATE_RESET_FAILED");
            Sleep(profile.action_backoff_ms);
            if (recordState() != profile.ready_state) return operationFailure("STALE_STATE_RESET_FAILED");
        }
        const uint64_t before = diagnosticSnapshot().packets;
        if (g_callEnded) return operationFailure("CALL_ENDED_BEFORE_START");
        diagnosticStage(RecordingStage::Command, "START_HTTP_SENT");
        if (!action("Start", head, body)) return false;
        LOGI("START_ACCEPTED wait_rtp_ms=%d repeat_start=false", profile.media_wait_ms);
        for (int elapsed = 0; elapsed < profile.media_wait_ms && !g_stopping && !g_callEnded; elapsed += 100) {
            if (diagnosticSnapshot().packets > before) { LOGI("START_MEDIA_CONFIRMED elapsed_ms=%d", elapsed); return true; }
            Sleep(100);
        }
        if (g_callEnded) return operationFailure("CALL_ENDED_BEFORE_MEDIA");
        const auto current = diagnosticSnapshot();
        if (current.attemptWav && current.packets > before) return true;
        if (current.attemptReply) return operationFailure("RTP_NOT_RECEIVED");
        if (current.attemptTcp) return operationFailure("CONTROL_NO_FRAME");
        return operationFailure("CONTROL_NOT_OBSERVED");
    }

    /// Send the Stop CGI once; an HTTP acknowledgement is not a state-machine proof.
    bool stopRecord() {
        std::lock_guard<std::mutex> guard(mutex_);
        if (g_offline) return operationFailure("OFFLINE_MODE");
        if ((activeDeviceProfile().capabilities & PR_CAP_WEB_API) == 0) return operationFailure("DEVICE_MODEL_UNSUPPORTED");
        string head, body;
        const bool ok = action("Stop", head, body);
        if (ok) LOGI("STOP_HTTP_ACCEPTED");
        return ok;
    }

    /// Check protected-page health independently of the last call's recording outcome.
    bool check() {
        std::lock_guard<std::mutex> guard(mutex_);
        const HealthResult previous = diagnosticSnapshot().phoneHealth;
        diagnosticUpdate([](DiagnosticSnapshot& value) { value.phoneHealth.status = 3; });
        const int state = recordState(true);
        if (state == -2) { diagnosticUpdate([&](DiagnosticSnapshot& value) { value.phoneHealth = previous; }); LOGI("PHONE_CHECK_DEFERRED call_arrived=true"); return false; }
        if (state < 0) {
            const char* code = stale_ ? "AUTH_EXPIRED" : "PHONE_STATE_UNAVAILABLE";
            diagnosticHealth(true, false, code); LOGW("%s check_only=true", code); return false;
        }
        LOGI("PHONE_CHECK record_status=%d control_port=%d event_port=%d", state, g_cfg.controlPort, g_cfg.hookPort);
        diagnosticHealth(true, true, "PHONE_CHECK_OK");
        return true;
    }

    /// Inspect the saved runtime profile using GET only; a real call remains the audio acceptance test.
    void checkCompatibility() {
        std::lock_guard<std::mutex> guard(mutex_);
        CompatibilityReport report = compatibilitySnapshot();
        report.items.clear(); report.checkedAt = diagnosticTime(); report.baselineAttempts = diagnosticSnapshot().attempts;
        report.externalTrigger = g_cfg.hookPort == 0;
        const auto add = [&](const char* key, const char* status, const char* advice) { report.items.push_back({key, status, advice}); };
        const auto done = [&](const char* verdict) { report.verdict = verdict; LOGI("COMPATIBILITY_RESULT verdict=%s checks=%zu readonly=true addresses_hidden=true", verdict, report.items.size()); publishCompatibility(report); };
        if (g_offline) { add("authentication", "skip", "offline"); done("offline"); return; }
        if (diagnosticSnapshot().callActive || g_sessionCount > 0) { add("idle", "pending", "idle"); done("deferred"); return; }
        const bool local = diagnosticSnapshot().localHealth.status == 1;
        add("local", local ? "pass" : "fail", local ? "local_ok" : "local_fix");
        const auto authentication = diagnosticSnapshot();
        if (!authentication.authenticated) {
            const char* advice = "auth_fix";
            if (authentication.detail == "AUTH_RECORD_PAGE_NOT_FOUND") advice = "record_page_not_found";
            else if (authentication.detail == "AUTH_RECORD_PAGE_UNAVAILABLE") advice = "record_page_unavailable";
            add("authentication", "pending", advice); done("unavailable"); return;
        }
        string head, body;
        if (!request("GET", activeDeviceProfile().record_page, "", head, body, true) || !protectedPage(head, body)) {
            const int status = responseStatus(head);
            if (loginPage(body) || status == 401) { stale_ = true; diagnosticUpdate([](DiagnosticSnapshot& state) { state.authenticated = false; }); diagnosticHealth(true, false, "AUTH_EXPIRED"); }
            add("authentication", "pending", requestDeferred_ ? "auth_fix" : status == 404 ? "record_page_not_found" : "record_page_unavailable");
            done(requestDeferred_ ? "deferred" : "unavailable"); return;
        }
        add("authentication", "pass", "auth_ok");
        notePhonePage(body);
        const PrDeviceProfile& profile = activeDeviceProfile();
        const auto fields = readPhoneForm(body);
        const char* required[] = {profile.field_enable, profile.field_type, profile.field_codec, profile.field_address, profile.field_port};
        for (const char* key : required) if (fields.find(key) == fields.end()) { add("profile", "pending", "profile_missing"); done("unsupported"); return; }
        report.recognizedProfile = true; add("profile", "pass", "profile_ok");
        const auto value = [&](const char* key) { return fields.at(key); };
        const bool enabled = value(profile.field_enable) == profile.value_enabled;
        const bool network = value(profile.field_type) == profile.value_network;
        const string codec = toLower(value(profile.field_codec));
        const bool supportedCodec = codec == toLower(profile.value_codec_pcma) || codec == toLower(profile.value_codec_pcmu);
        const bool address = value(profile.field_address) == g_cfg.advertiseIp;
        const bool port = configurationInteger(value(profile.field_port)) == g_cfg.controlPort;
        add("enabled", enabled ? "pass" : "fail", enabled ? "enabled_ok" : "enabled_fix");
        add("mode", network ? "pass" : "fail", network ? "mode_ok" : "mode_fix");
        add("codec", supportedCodec ? "pass" : "fail", supportedCodec ? "codec_ok" : "codec_fix");
        add("address", address ? "pass" : "fail", address ? "address_ok" : "address_fix");
        add("control_port", port ? "pass" : "fail", port ? "port_ok" : "port_fix");
        bool callbacks = true;
        if (report.externalTrigger) add("callbacks", "skip", "external");
        else {
            if (!request("GET", profile.action_page, "", head, body, true) || head.find("200") == string::npos || loginPage(body)) {
                if (loginPage(body) || head.find("401") != string::npos) { stale_ = true; diagnosticUpdate([](DiagnosticSnapshot& state) { state.authenticated = false; }); diagnosticHealth(true, false, "AUTH_EXPIRED"); }
                add("callbacks", "pending", "callbacks_read"); done(requestDeferred_ ? "deferred" : "unavailable"); return;
            }
            const auto actions = readPhoneForm(body);
            const auto established = actions.find(profile.field_established), ended = actions.find(profile.field_terminated);
            if (established == actions.end() || ended == actions.end()) { add("callbacks", "pending", "callbacks_missing"); done("unsupported"); return; }
            const bool est = compatibleCallback(established->second, prCanonicalToken(profile, PR_EVENT_ESTABLISHED)), end = compatibleCallback(ended->second, prCanonicalToken(profile, PR_EVENT_TERMINATED));
            callbacks = est && end;
            if (g_cfg.phoneAddressMode == "dhcp") {
                const auto acceptable = [&](const char* key, const char* event, bool& owned) {
                    const auto field = actions.find(key);
                    if (field == actions.end()) { owned = false; return true; }
                    if (trim(field->second).empty()) return false;
                    if (compatibleCallback(field->second, event)) return true;
                    owned = false; return true;
                };
                bool owned = true;
                const bool tracking = phonePaired() && acceptable(profile.field_setup_completed, prCanonicalToken(profile, PR_EVENT_READY), owned) && acceptable(profile.field_ip_change, prCanonicalToken(profile, PR_EVENT_ADDRESS), owned);
                callbacks = callbacks && tracking;
                add("address_callbacks", tracking ? "pass" : "fail", !tracking ? "pairing_fix" : owned ? "callback_ok" : "address_kept");
            }
            add("established", est ? "pass" : "fail", est ? "callback_ok" : "callback_fix");
            add("terminated", end ? "pass" : "fail", end ? "callback_ok" : "callback_fix");
        }
        add("runtime", "pending", "call_test"); add("speech", "pending", "speech");
        done(local && enabled && network && supportedCodec && address && port && callbacks ? "ready" : "settings");
    }

    /// Report whether a previous action observed a login page or authentication rejection.
    bool staleSession() const { return stale_; }

private:
    /// Mark authentication failure with optional safe evidence, retaining the existing diagnostic code.
    bool authFailure(const char* code, bool background = false, const char* detail = "") {
        readyObserved_ = 0;
        diagnosticUpdate([](DiagnosticSnapshot& state) { state.authenticated = false; });
        diagnosticHealth(true, false, code);
        diagnosticStage(RecordingStage::Failed, code, detail);
        if (background) {
            // The health timer retries every minute; one line per five minutes keeps the event list readable.
            static ULONGLONG lastBackgroundFailure = 0;
            const ULONGLONG now = GetTickCount64();
            if (now - lastBackgroundFailure > 300000) { lastBackgroundFailure = now; LOGW("%s background=true", code); }
        } else LOGE("%s", code);
        return false;
    }

    /// Mark protected-page authentication success independently of listener readiness.
    bool authSuccess(const char* code) {
        stale_ = false;
        diagnosticUpdate([&](DiagnosticSnapshot& state) { state.authenticated = true; if (!state.callActive) { state.code = code; state.stage = RecordingStage::Waiting; } });
        diagnosticHealth(true, true, code);
        LOGI("%s", code); return true;
    }

    /// Expose a stable action failure code and return false for worker orchestration.
    bool operationFailure(const char* code) {
        diagnosticStage(RecordingStage::Failed, code); LOGW("%s", code); return false;
    }

    /// Identify the active component's HTTP-200 login-page disguise.
    static bool loginPage(const string& body) {
        const char* const* marker = activeDeviceProfile().login_page_markers;
        if (!marker) return false;
        for (; *marker; ++marker) if (*marker && body.find(*marker) != string::npos) return true;
        return false;
    }

    /// Read the status code from the HTTP status line without searching header values.
    static int responseStatus(const string& head) {
        std::istringstream statusLine(head.substr(0, head.find("\r\n")));
        string protocol;
        int status = 0;
        statusLine >> protocol >> status;
        return status;
    }

    /// Require an authenticated recording page, not merely a successful HTTP status.
    static bool protectedPage(const string& head, const string& body) {
        const char* marker = prText(activeDeviceProfile().protected_marker);
        return head.find("200") != string::npos && !loginPage(body) && marker[0] && body.find(marker) != string::npos;
    }

    /// Parse recording state using the device page already cleaned by the HTTP transport.
    int recordState(bool idleOnly = false) {
        readyObserved_ = 0;
        string head, body;
        if (!request("GET", activeDeviceProfile().record_page, "", head, body, idleOnly) || !protectedPage(head, body)) {
            if (requestDeferred_) return -2;
            if (loginPage(body)) { stale_ = true; diagnosticUpdate([](DiagnosticSnapshot& state) { state.authenticated = false; }); }
            return -1;
        }
        return rememberRecordState(body);
    }

    /// Retain only a protected-page idle observation, bounded to one health-check cycle.
    int rememberRecordState(const string& body) {
        const PrDeviceProfile& profile = activeDeviceProfile();
        std::smatch match;
        const int state = profile.record_status_regex[0] && std::regex_search(body, match, std::regex(profile.record_status_regex)) ? atoi(match[1].str().c_str()) : -1;
        readyObserved_ = state == profile.ready_state ? GetTickCount64() : 0;
        return state;
    }

    /// Post one CGI action; only explicit HTTP 503 permits a bounded retry.
    bool action(const char* name, string& head, string& body) {
        // An accepted Stop is not proof of idle state, and a failed Start may have
        // reached the phone. Either action consumes the previous ready observation.
        readyObserved_ = 0;
        stale_ = false;
        const PrDeviceProfile& profile = activeDeviceProfile();
        const char* path = std::strcmp(name, "Start") == 0 ? profile.start_path : std::strcmp(name, "Stop") == 0 ? profile.stop_path : "";
        if (!path || !*path) return operationFailure("DEVICE_MODEL_UNSUPPORTED");
        for (int attempt = 0; attempt < 3 && !g_stopping; ++attempt) {
            if (!request("POST", path, string(profile.action_body_prefix) + name, head, body)) return operationFailure("HTTP_TRANSPORT_FAILED");
            if (head.find("503") != string::npos) {
                const int backoff = profile.action_backoff_ms * (attempt + 1);
                LOGW("HTTP_BUSY action=%s attempt=%d backoff_ms=%d", name, attempt + 1, backoff);
                if (attempt < 2) { Sleep(backoff); continue; }
                return operationFailure("PHONE_BUSY");
            }
            if (head.find("401") != string::npos || loginPage(body)) {
                stale_ = true;
                diagnosticUpdate([](DiagnosticSnapshot& state) { state.authenticated = false; });
                return operationFailure("AUTH_EXPIRED");
            }
            if (head.find("200") == string::npos) return operationFailure("HTTP_ACTION_REJECTED");
            return true;
        }
        return false;
    }

    /// Identify the device a cached session belongs to; a DHCP address change or another phone must not reuse it.
    static string cookieScope() { return g_cfg.phoneMac + "|" + phoneAddress() + ":" + std::to_string(g_cfg.phonePort); }

    /// Read the session cache, accepting the older unscoped format for migration.
    void loadCookie() {
        std::ifstream input(".phone_cookie", std::ios::binary);
        char buffer[8193]; input.read(buffer, sizeof(buffer));
        const size_t length = static_cast<size_t>(input.gcount());
        if (length > 8192) { LOGW("COOKIE_CACHE_TOO_LARGE"); return; }
        const string value(buffer, length);
        string plain;
        if (!unprotectLocalSecret(trim(value), plain)) return;
        const size_t split = plain.find('\n');
        const string scope = split == string::npos ? "" : plain.substr(0, split);
        const string cookie = split == string::npos ? plain : plain.substr(split + 1);
        if (!scope.empty() && scope != cookieScope()) { LOGI("COOKIE_CACHE_SCOPE_CHANGED"); return; }
        if (cookie.size() >= 8 && cookie.size() <= 128) cookie_ = cookie;
    }

    /// Persist a validated cookie using account-bound Windows encryption, tagged with its device scope.
    void saveCookie() {
        string encoded;
        if (!protectLocalSecret(cookieScope() + "\n" + cookie_, encoded)) { LOGW("COOKIE_SAVE_FAILED encrypt=true"); return; }
        std::ofstream output(".phone_cookie", std::ios::binary | std::ios::trunc);
        output << encoded;
        if (!output) LOGW("COOKIE_SAVE_FAILED storage=true");
    }

    /// Encode form fields without changing the existing Fanvil challenge inputs.
    static string urlEncode(const string& text) {
        string result;
        for (unsigned char value : text) {
            if (isalnum(value) || value == '-' || value == '_' || value == '.' || value == '~') result += static_cast<char>(value);
            else if (value == ' ') result += '+';
            else { char hex[4]; snprintf(hex, sizeof(hex), "%%%02X", value); result += hex; }
        }
        return result;
    }

    /// Extract a case-insensitive header value without retaining the complete response in logs.
    static string headerValue(const string& head, const string& name) {
        const string prefix = toLower(name) + ":";
        const string lower = toLower(head);
        size_t line = head.find("\r\n");
        while (line != string::npos) {
            line += 2;
            const size_t end = head.find("\r\n", line);
            if (lower.compare(line, prefix.size(), prefix) == 0)
                return trim(head.substr(line + prefix.size(), end - line - prefix.size()));
            line = end;
        }
        return "";
    }

    /// Identify how many bytes are needed before a response can be used.
    enum class ResponseFraming { Close, Length, Chunked, Invalid };

    /// Interpret the phone's response headers. Transfer-Encoding takes precedence over Content-Length.
    static ResponseFraming responseFraming(const string& head, size_t& length) {
        const string transfer = toLower(headerValue(head, "Transfer-Encoding"));
        if (!transfer.empty()) {
            const size_t comma = transfer.rfind(',');
            const string coding = comma == string::npos ? transfer : trim(transfer.substr(comma + 1));
            return coding == "chunked" ? ResponseFraming::Chunked : ResponseFraming::Close;
        }
        const string value = headerValue(head, "Content-Length");
        if (value.empty()) return ResponseFraming::Close;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), length);
        return parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size()
            ? ResponseFraming::Length : ResponseFraming::Invalid;
    }

    /// Incrementally validate and decode standard chunks as socket reads arrive.
    struct ResponseChunks {
        /// Offset of the next chunk-size line in the unmodified body.
        size_t offset = 0;
        /// Whether the body has started using standard chunk framing.
        bool framed = false;
        /// Decoded payload from chunks whose size and trailing CRLF have been verified.
        string content;

        /// Return true once all chunks and the optional trailer are complete.
        bool receive(std::string_view body) {
            for (;;) {
                const size_t lineEnd = body.find("\r\n", offset);
                if (lineEnd == std::string_view::npos) return false;
                auto digits = body.substr(offset, lineEnd - offset);
                digits = digits.substr(0, digits.find(';'));
                size_t length = 0;
                if (digits.empty()) return false;
                const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), length, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size()) return false;
                framed = true;
                const size_t start = lineEnd + 2;
                if (length == 0)
                    return body.compare(start, 2, "\r\n") == 0 || body.find("\r\n\r\n", start) != std::string_view::npos;
                if (body.size() - start < 2 || length > body.size() - start - 2) return false;
                const size_t end = start + length;
                if (body.compare(end, 2, "\r\n") != 0) return false;
                content.append(body.data() + start, length);
                offset = end + 2;
            }
        }
    };

    /// Reuse the known device-specific dechunking contract for legacy malformed responses.
    static string dechunk(const string& raw) {
        if (raw.find("\r\n") == string::npos) {
            const size_t newline = raw.find('\n');
            if (newline == string::npos) return raw;
            const string first = trim(raw.substr(0, newline));
            if (!first.empty() && first.size() <= 8 && first.find_first_not_of("0123456789abcdefABCDEF") == string::npos) return trim(raw.substr(newline + 1));
            return raw;
        }
        string result;
        size_t position = 0;
        while (position < raw.size()) {
            const size_t end = raw.find("\r\n", position);
            if (end == string::npos) { result += raw.substr(position); break; }
            string length = trim(raw.substr(position, end - position));
            length = length.substr(0, length.find(';'));
            if (length.empty() || length.size() > 8 || length.find_first_not_of("0123456789abcdefABCDEF") != string::npos) { result += raw.substr(position); break; }
            const unsigned long bytes = strtoul(length.c_str(), NULL, 16);
            if (!bytes) break;
            const size_t start = end + 2;
            result += raw.substr(start, std::min<size_t>(bytes, raw.size() - start));
            if (bytes > raw.size() - start) break;
            position = start + bytes;
            if (raw.compare(position, 2, "\r\n") == 0) position += 2;
        }
        return result.empty() ? raw : result;
    }

    /// Perform one paced, bounded IPv4 HTTP exchange; record metadata only.
    bool request(const string& method, const string& path, const string& body, string& head, string& content, bool idleOnly = false) {
        head.clear(); content.clear();
        requestDeferred_ = false;
        if (g_offline || g_stopping) return false;
        const string target = phoneAddress();
        if (target.empty()) { LOGW("PHONE_ADDRESS_UNRESOLVED"); return false; }
        if (target != endpoint_) { if (!endpoint_.empty()) cookie_.clear(); readyObserved_ = 0; endpoint_ = target; }
        if (lastCompleted_ != std::chrono::steady_clock::time_point{})
            std::this_thread::sleep_until(lastCompleted_ + std::chrono::milliseconds(activeDeviceProfile().quiet_interval_ms));
        if (idleOnly && (diagnosticSnapshot().callActive || g_sessionCount > 0)) { requestDeferred_ = true; return false; }
        /// Retain pacing on every return path, including partial/failed exchanges.
        struct CompleteExchange {
            /// Owning client's last completed HTTP exchange timestamp.
            std::chrono::steady_clock::time_point& completed;
            /// Start the next device quiet interval when this exchange finishes.
            ~CompleteExchange() { completed = std::chrono::steady_clock::now(); }
        } completion{lastCompleted_};
        const ULONGLONG started = GetTickCount64();
        SOCKET connection = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (connection == INVALID_SOCKET) return false;
        u_long nonblocking = 1; ioctlsocket(connection, FIONBIO, &nonblocking);
        sockaddr_in address{}; address.sin_family = AF_INET; address.sin_port = htons(static_cast<u_short>(g_cfg.phonePort));
        InetPtonA(AF_INET, target.c_str(), &address.sin_addr);
        int connected = connect(connection, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        if (connected != 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set writable, errors; FD_ZERO(&writable); FD_ZERO(&errors); FD_SET(connection, &writable); FD_SET(connection, &errors);
            timeval wait{3, 0};
            connected = select(0, NULL, &writable, &errors, &wait);
            int error = 0, length = sizeof(error);
            if (connected > 0) getsockopt(connection, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length);
            connected = connected > 0 && !error ? 0 : SOCKET_ERROR;
        }
        if (connected != 0) { LOGE("HTTP_CONNECT_FAILED target=%s:%d", target.c_str(), g_cfg.phonePort); closesocket(connection); return false; }
        if (idleOnly && (diagnosticSnapshot().callActive || g_sessionCount > 0)) { requestDeferred_ = true; closesocket(connection); return false; }
        std::ostringstream request;
        request << method << ' ' << path << " HTTP/1.1\r\nHost: " << target << "\r\nUser-Agent: Mozilla/5.0\r\n";
        if (!body.empty()) request << "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: " << body.size() << "\r\n";
        request << "Referer: http://" << target << path << "\r\n";
        if (!cookie_.empty()) request << "Cookie: " << activeDeviceProfile().cookie_name << '=' << cookie_ << "\r\n";
        request << "Connection: keep-alive\r\n\r\n" << body;
        const string payload = request.str();
        const string safePath = path.substr(0, path.find('?'));
        LOGI("HTTP_SEND method=%s path=%s bytes=%zu cookie_present=%d", method.c_str(), safePath.c_str(), payload.size(), !cookie_.empty());
        if (!sendComplete(connection, payload, 3000)) { LOGE("HTTP_SEND_FAILED wsa=%d", WSAGetLastError()); closesocket(connection); return false; }
        if (path == activeDeviceProfile().start_path) diagnosticUpdate([](DiagnosticSnapshot& state) { state.attemptHttp = true; });
        string response;
        size_t bodyStart = string::npos, length = 0;
        ResponseFraming framing = ResponseFraming::Close;
        ResponseChunks chunks;
        const ULONGLONG deadline = GetTickCount64() + 6000;
        bool complete = false, orderlyClose = false;
        while (GetTickCount64() < deadline && !g_stopping) {
            if (idleOnly && (diagnosticSnapshot().callActive || g_sessionCount > 0)) { requestDeferred_ = true; break; }
            fd_set readable; FD_ZERO(&readable); FD_SET(connection, &readable);
            timeval wait{0, 200000};
            const int ready = select(0, &readable, NULL, NULL, &wait);
            if (ready == SOCKET_ERROR) break;
            if (!ready) continue;
            char buffer[8192];
            const int received = recv(connection, buffer, sizeof(buffer), 0);
            if (!received) { orderlyClose = true; break; }
            if (received == SOCKET_ERROR) { if (WSAGetLastError() == WSAEWOULDBLOCK) continue; break; }
            const size_t priorSize = response.size();
            response.append(buffer, received);
            if (response.size() > 4 * 1024 * 1024) { LOGE("HTTP_RESPONSE_LIMIT"); break; }
            if (bodyStart == string::npos) {
                const size_t split = response.find("\r\n\r\n", priorSize > 3 ? priorSize - 3 : 0);
                if (split == string::npos) continue;
                head = response.substr(0, split);
                bodyStart = split + 4;
                framing = responseFraming(head, length);
                if (framing == ResponseFraming::Invalid) break;
            }
            const std::string_view receivedBody(response.data() + bodyStart, response.size() - bodyStart);
            if (framing == ResponseFraming::Chunked) complete = chunks.receive(receivedBody);
            else if (framing == ResponseFraming::Length) complete = receivedBody.size() >= length;
            // The phone can keep the socket open after a complete reply. It can also reset
            // a close-requested connection before the final chunk has reached the client.
            if (complete) break;
        }
        closesocket(connection);
        if (requestDeferred_) return false;
        if (complete && framing == ResponseFraming::Chunked) content = std::move(chunks.content);
        else if (complete && framing == ResponseFraming::Length) content = response.substr(bodyStart, length);
        else if (bodyStart != string::npos && orderlyClose && framing == ResponseFraming::Close)
            content = response.substr(bodyStart);
        else if (bodyStart != string::npos && orderlyClose && framing == ResponseFraming::Chunked && !chunks.framed)
            content = dechunk(response.substr(bodyStart)); // Some legacy phones advertise chunking for plain or LF-only bodies.
        else { LOGE("HTTP_RESPONSE_INCOMPLETE bytes=%zu elapsed_ms=%llu", response.size(), GetTickCount64() - started); return false; }
        LOGI("HTTP_RESULT method=%s path=%s status=%s body_bytes=%zu login_page=%d elapsed_ms=%llu", method.c_str(), safePath.c_str(), head.substr(0, head.find("\r\n")).c_str(), content.size(), loginPage(content), GetTickCount64() - started);
        return true;
    }

    /// Let a phone page refine automatic matching. An active call keeps the current component.
    void notePhonePage(const string& body) {
        if (diagnosticSnapshot().callActive || g_sessionCount > 0) return;
        const auto before = deviceModels().selection();
        const auto after = deviceModels().observeHttpBody(body);
        if (after.id != before.id) LOGI("DEVICE_MODEL_SELECTED id=%s reason=%s score=%d", after.id.c_str(), after.reason.c_str(), after.score);
    }

    /// Current authentication cookie; never included in diagnostic exports.
    string cookie_;
    /// Bind in-memory authentication and readiness to one resolved target.
    string endpoint_;
    /// Most recent action observed authentication expiry.
    bool stale_ = false;
    /// Monotonic time of the last protected-page idle state, invalidated by all actions.
    ULONGLONG readyObserved_ = 0;
    /// Idle checks yield to a newly established call instead of delaying its recording command.
    bool requestDeferred_ = false;
    /// High-resolution completion time; each following exchange waits at least 1.1 seconds.
    std::chrono::steady_clock::time_point lastCompleted_{};
    /// Serialize authentication, checks and Start/Stop without locking the GUI thread.
    std::mutex mutex_;
};

#include "phone_setup_client.hpp"
