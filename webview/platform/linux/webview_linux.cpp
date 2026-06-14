// This file is part of Desktop App Toolkit,
// a set of libraries for developing nice desktop applications.
//
// For license and copyright information please follow this link:
// https://github.com/desktop-app/legal/blob/master/LEGAL
//
#include "webview/platform/linux/webview_linux.h"

#include "base/random.h"

#ifdef WEBVIEW_QTWEBENGINE
#include "webview/platform/linux/webview_linux_qtwebengine.h"
#else // WEBVIEW_QTWEBENGINE
#include "webview/platform/linux/webview_linux_webkitgtk.h"
#endif // WEBVIEW_QTWEBENGINE

namespace Webview {

#ifdef WEBVIEW_QTWEBENGINE

Available Availability() {
	return QtWebEngine::Availability();
}

bool SupportsEmbedAfterCreate() {
	return true;
}

bool SeparateStorageIdSupported() {
	return QtWebEngine::SeparateStorageIdSupported();
}

std::unique_ptr<Interface> CreateInstance(Config config) {
	return QtWebEngine::CreateInstance(std::move(config));
}

void RegisterStartupHook() {
	QtWebEngine::RegisterStartupHook();
}

// The QtWebEngine backend runs in-process, so the WebKitGTK helper subprocess
// entry points used by the platform launcher are provided as no-ops to keep it
// linking without pulling in the WebKitGTK backend.
namespace WebKitGTK {

int Exec() {
	return 0;
}

void SetSocketPath(const std::string &socketPath) {
}

} // namespace WebKitGTK

#else // WEBVIEW_QTWEBENGINE

Available Availability() {
	return WebKitGTK::Availability();
}

bool SupportsEmbedAfterCreate() {
	return true;
}

bool SeparateStorageIdSupported() {
	return true;
}

std::unique_ptr<Interface> CreateInstance(Config config) {
	return WebKitGTK::CreateInstance(std::move(config));
}

void RegisterStartupHook() {
}

#endif // WEBVIEW_QTWEBENGINE

std::string GenerateStorageToken() {
	constexpr auto kSize = 16;
	auto result = std::string(kSize, ' ');
	base::RandomFill(result.data(), result.size());
	return result;
}

void ClearStorageDataByToken(const std::string &token) {
}

} // namespace Webview
