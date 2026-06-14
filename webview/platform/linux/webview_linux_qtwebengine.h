// This file is part of Desktop App Toolkit,
// a set of libraries for developing nice desktop applications.
//
// For license and copyright information please follow this link:
// https://github.com/desktop-app/legal/blob/master/LEGAL
//
#pragma once

#include "webview/platform/linux/webview_linux.h"
#include "base/basic_types.h"

#include <QtCore/QObject>
#include <QtCore/QString>

namespace Webview::QtWebEngine {

// Exposed to JavaScript through QWebChannel as the `external` object so that
// `window.external.invoke(string)` is delivered to the C++ message handler,
// matching the contract of the WebKitGTK and WKWebView backends.
//
// Declared in the header (not the .cpp) because lib_webview is built without
// AUTOMOC for its existing sources; AUTOMOC is enabled only when the
// QtWebEngine backend is compiled, and a Q_OBJECT type in a header is the
// pattern the rest of the toolkit follows.
class Bridge final : public QObject {
	Q_OBJECT
public:
	Bridge(QObject *parent, Fn<void(std::string)> handler);

public Q_SLOTS:
	void invoke(const QString &message);

private:
	Fn<void(std::string)> _handler;

};

[[nodiscard]] Available Availability();
[[nodiscard]] std::unique_ptr<Interface> CreateInstance(Config config);
[[nodiscard]] bool SeparateStorageIdSupported();

// Called once, before QApplication is constructed.
void RegisterStartupHook();

} // namespace Webview::QtWebEngine
