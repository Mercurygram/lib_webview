// This file is part of Desktop App Toolkit,
// a set of libraries for developing nice desktop applications.
//
// For license and copyright information please follow this link:
// https://github.com/desktop-app/legal/blob/master/LEGAL
//
#include "webview/platform/linux/webview_linux_qtwebengine.h"

#include "webview/platform/linux/webview_linux_http_server.h"
#include "webview/webview_data_stream.h"
#include "base/assertion.h"
#include "base/debug_log.h"
#include "base/unique_qptr.h"
#include "base/weak_ptr.h"

#include <crl/crl.h>
#include <rpl/variable.h>

#include <format>

#include <QtCore/QCoreApplication>
#include <QtCore/QEvent>
#include <QtCore/QFile>
#include <QtCore/QLibraryInfo>
#include <QtCore/QUrl>
#include <QtCore/QUuid>
#include <QtGui/QDesktopServices>
#include <QtNetwork/QAuthenticator>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QTcpSocket>
#include <QtWidgets/QWidget>

#include <QtWebChannel/QWebChannel>
#include <QtWebEngineCore/QWebEngineHistory>
#include <QtWebEngineCore/QWebEngineNewWindowRequest>
#include <QtWebEngineCore/QWebEnginePage>
#include <QtWebEngineCore/QWebEngineProfile>
#include <QtWebEngineCore/QWebEngineScript>
#include <QtWebEngineCore/QWebEngineScriptCollection>
#include <QtWebEngineCore/QWebEngineSettings>
#include <QtWebEngineWidgets/QWebEngineView>

namespace Webview::QtWebEngine {
namespace {

constexpr auto kDataHost = "127.0.0.1";
constexpr auto kMaxScriptMessageBytes = 1024 * 1024;

// MainWorld so that the page's own scripts (the bot/payments/IV bridges that
// call `window.external.invoke`) can see the channel object we install.
constexpr auto kWorldId = quint32(QWebEngineScript::MainWorld);

[[nodiscard]] QString QWebChannelScript() {
	// The script is process-constant, so read it once and reuse it across every
	// Instance instead of touching the filesystem on each panel construction.
	static const QString kScript = [] {
		const auto read = [](const QString &path) {
			auto file = QFile(path);
			return file.open(QIODevice::ReadOnly)
				? QString::fromUtf8(file.readAll())
				: QString();
		};
		// Registered as a Qt resource by the QtWebChannel module; fall back to
		// the on-disk copy shipped alongside Qt (e.g. inside the Flatpak
		// runtime).
		if (auto result = read(u":/qtwebchannel/qwebchannel.js"_q)
				; !result.isEmpty()) {
			return result;
		}
		const auto onDisk = QLibraryInfo::path(QLibraryInfo::DataPath)
			+ u"/webchannel/qwebchannel.js"_q;
		if (auto result = read(onDisk); !result.isEmpty()) {
			return result;
		}
		LOG(("WebView Error: Could not load qwebchannel.js."));
		return QString();
	}();
	return kScript;
}

[[nodiscard]] QString ExternalBridgeScript() {
	return uR"(
(function() {
	if (window !== window.top) {
		return;
	}
	let bridge = null;
	const queue = [];
	Object.defineProperty(window, 'external', {
		value: Object.freeze({
			invoke: function(s) {
				if (bridge) {
					bridge.invoke(String(s));
				} else {
					queue.push(String(s));
				}
			}
		}),
		configurable: false,
		writable: false
	});
	new QWebChannel(qt.webChannelTransport, function(channel) {
		bridge = channel.objects.external;
		while (queue.length) {
			bridge.invoke(queue.shift());
		}
	});
})();
)"_q;
}

// QtWebEngine delivers input to internal child widgets, so an event filter on
// the view alone never sees clicks/keys inside the page. Filter the application
// instead and scope to events whose top-level window is the webview's, matching
// the WKWebView backend (same-window interaction). Only the cheap event-type and
// widget checks run here — no RTTI casts (QtWebEngine ships QtQuick types built
// `-fno-rtti`, so a dynamic_cast on them would crash).
class InteractionFilter final : public QObject {
public:
	InteractionFilter(
		QObject *parent,
		QPointer<QWidget> view,
		Fn<void()> onInteraction)
	: QObject(parent)
	, _view(view)
	, _onInteraction(std::move(onInteraction)) {
		if (const auto app = QCoreApplication::instance()) {
			app->installEventFilter(this);
		}
	}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override {
		const auto type = event->type();
		if ((type == QEvent::MouseButtonPress || type == QEvent::KeyPress)
			&& _view
			&& watched->isWidgetType()
			&& static_cast<QWidget*>(watched)->window() == _view->window()
			&& _onInteraction) {
			_onInteraction();
		}
		return false;
	}

private:
	QPointer<QWidget> _view;
	Fn<void()> _onInteraction;

};

class Page;

class Instance final : public Interface, public ::base::has_weak_ptr {
public:
	Instance();
	~Instance();

	[[nodiscard]] bool create(Config config);

	void navigate(std::string url) override;
	void navigateToData(std::string id) override;
	void reload() override;

	void init(std::string js) override;
	void eval(std::string js) override;

	void focus() override;
	void setInteractionHandler(Fn<void()> handler) override;

	void setOpaqueBg(QColor opaqueBg) override;
	void resize(int width, int height) override;
	void setFullscreen(bool fullscreen) override;

	QWidget *widget() override;

	void refreshNavigationHistoryState() override;
	auto navigationHistoryState()
		-> rpl::producer<NavigationHistoryState> override;

	ZoomController *zoomController() override;

	[[nodiscard]] std::string dataDomain() const;

private:
	class Zoom final : public ZoomController {
	public:
		explicit Zoom(QPointer<QWebEngineView> view) : _view(view) {
		}
		rpl::producer<int> zoomValue() override {
			return _value.value();
		}
		void setZoom(int value) override {
			if (_view) {
				_view->setZoomFactor(value / 100.);
			}
			_value = value;
		}
	private:
		QPointer<QWebEngineView> _view;
		rpl::variable<int> _value = 100;
	};

	void addScript(const QString &source);
	void updateHistoryStates();
	bool startDataServer();
	void dataRequest(
		DataResponse resolved,
		QTcpSocket *socket,
		const std::string &resourceId,
		std::int64_t requestedOffset,
		std::int64_t requestedLimit,
		bool headersWritten,
		const std::shared_ptr<HttpServer::Guard> &guard);

	QWebEngineProfile *_profile = nullptr;
	base::unique_qptr<QWidget> _widget;
	QPointer<QWebEngineView> _view;
	QPointer<Page> _page;
	QPointer<QWebChannel> _channel;
	QPointer<Bridge> _bridge;

	std::optional<Zoom> _zoom;

	std::optional<HttpServer> _dataServer;
	std::string _dataPassword;
	quint16 _dataPort = 0;

	Fn<void(bool)> _navigationDoneHandler;
	Fn<DataResult(DataRequest)> _dataRequestHandler;
	Fn<void()> _externalWindowCloseHandler;
	Fn<void()> _interactionHandler;

	rpl::variable<NavigationHistoryState> _navigationHistoryState;
	WindowMode _mode = WindowMode::Embedded;
	bool _debug = false;

};

class Page final : public QWebEnginePage {
public:
	Page(
		QWebEngineProfile *profile,
		QObject *parent,
		Fn<bool(std::string, bool)> navigationStart,
		Fn<DialogResult(DialogArgs)> dialog,
		not_null<Instance*> instance)
	: QWebEnginePage(profile, parent)
	, _navigationStart(std::move(navigationStart))
	, _dialog(std::move(dialog))
	, _instance(instance) {
	}

protected:
	bool acceptNavigationRequest(
			const QUrl &url,
			NavigationType type,
			bool isMainFrame) override {
		if (!isMainFrame) {
			return true;
		}
		const auto string = url.toString().toStdString();
		const auto domain = _instance->dataDomain();
		if (!domain.empty() && string.starts_with(domain)) {
			return true;
		} else if (_navigationStart && !_navigationStart(string, false)) {
			return false;
		}
		return true;
	}

	void javaScriptAlert(
			const QUrl &securityOrigin,
			const QString &msg) override {
		if (_dialog) {
			_dialog(DialogArgs{
				.type = DialogType::Alert,
				.text = msg.toStdString(),
				.url = securityOrigin.toString().toStdString(),
			});
		}
	}

	bool javaScriptConfirm(
			const QUrl &securityOrigin,
			const QString &msg) override {
		if (!_dialog) {
			return false;
		}
		return _dialog(DialogArgs{
			.type = DialogType::Confirm,
			.text = msg.toStdString(),
			.url = securityOrigin.toString().toStdString(),
		}).accepted;
	}

	bool javaScriptPrompt(
			const QUrl &securityOrigin,
			const QString &msg,
			const QString &defaultValue,
			QString *result) override {
		if (!_dialog) {
			return false;
		}
		const auto resolved = _dialog(DialogArgs{
			.type = DialogType::Prompt,
			.value = defaultValue.toStdString(),
			.text = msg.toStdString(),
			.url = securityOrigin.toString().toStdString(),
		});
		if (resolved.accepted && result) {
			*result = QString::fromStdString(resolved.text);
		}
		return resolved.accepted;
	}

private:
	Fn<bool(std::string, bool)> _navigationStart;
	Fn<DialogResult(DialogArgs)> _dialog;
	not_null<Instance*> _instance;

};

Instance::Instance() = default;

Instance::~Instance() {
	base::take(_widget);
	delete _profile;
}

bool Instance::create(Config config) {
	_mode = config.mode;
	_debug = config.debug;
	_navigationDoneHandler = std::move(config.navigationDoneHandler);
	_dataRequestHandler = std::move(config.dataRequestHandler);
	_externalWindowCloseHandler = std::move(config.externalWindowCloseHandler);

	// A named profile is persistent (an unnamed one is off-the-record). Use a
	// per-token storage name for isolated sessions and a fixed shared one for
	// the legacy/default storage id.
	const auto token = config.userDataToken;
	const auto isolated = !token.empty()
		&& token != LegacyStorageIdToken().toStdString();
	const auto storageName = isolated
		? QString::fromUtf8(
			QByteArray::fromRawData(token.data(), token.size()).toHex())
		: u"webview"_q;
	_profile = new QWebEngineProfile(storageName);
	if (!config.userDataPath.empty()) {
		const auto path = QString::fromStdString(config.userDataPath)
			+ (isolated ? ('/' + storageName) : QString());
		_profile->setPersistentStoragePath(path);
		_profile->setCachePath(path + u"/cache"_q);
	}
	_profile->setPersistentCookiesPolicy(
		QWebEngineProfile::ForcePersistentCookies);

	const auto parent = (_mode == WindowMode::External)
		? nullptr
		: config.parent;
	const auto navigationStartHandler = config.navigationStartHandler;
	_view = new QWebEngineView(parent);
	_page = new Page(
		_profile,
		_view.data(),
		navigationStartHandler,
		std::move(config.dialogHandler),
		this);
	_view->setPage(_page);
	_widget.reset(_view.data());

	// QtWebEngine disables JS clipboard access by default; WebKitGTK allowed it,
	// so bot web apps' "Copy" buttons (navigator.clipboard / execCommand) work.
	_page->settings()->setAttribute(
		QWebEngineSettings::JavascriptCanAccessClipboard,
		true);
	_page->settings()->setAttribute(
		QWebEngineSettings::JavascriptCanPaste,
		true);
	// WebKitGTK let IV article videos / GIFs autoplay; QtWebEngine gates media
	// on a user gesture by default, so opt out to keep that behaviour.
	_page->settings()->setAttribute(
		QWebEngineSettings::PlaybackRequiresUserGesture,
		false);

	if (_debug) {
		_page->settings()->setAttribute(
			QWebEngineSettings::JavascriptCanOpenWindows,
			true);
	}

	_channel = new QWebChannel(_page.data());
	_bridge = new Bridge(_channel.data(), [
		weak = base::make_weak(this),
		handler = std::move(config.messageHandler)
	](std::string message) {
		if (weak && handler) {
			handler(Message{ .text = std::move(message) });
		}
	});
	_channel->registerObject(u"external"_q, _bridge.data());
	_page->setWebChannel(_channel.data(), kWorldId);

	_page->connect(_page, &QWebEnginePage::urlChanged, _page, [=] {
		updateHistoryStates();
	});
	_page->connect(_page, &QWebEnginePage::titleChanged, _page, [=] {
		updateHistoryStates();
	});
	_page->connect(_page, &QWebEnginePage::loadFinished, _page, [=](bool ok) {
		if (_navigationDoneHandler) {
			_navigationDoneHandler(ok);
		}
		updateHistoryStates();
	});
	_page->connect(
		_page,
		&QWebEnginePage::authenticationRequired,
		_page,
		[=](const QUrl &url, QAuthenticator *authenticator) {
			if (url.host() == QString::fromUtf8(kDataHost)
					&& url.port() == int(_dataPort)) {
				authenticator->setUser(QString());
				authenticator->setPassword(
					QString::fromStdString(_dataPassword));
			}
		});
	_page->connect(
		_page,
		&QWebEnginePage::newWindowRequested,
		_page,
		[=, handler = navigationStartHandler](
				QWebEngineNewWindowRequest &request) {
			const auto url = request.requestedUrl();
			if (handler && handler(url.toString().toStdString(), true)) {
				QDesktopServices::openUrl(url);
			}
		});

	_zoom.emplace(_view);

	// Parented to the view, so it is removed from the application filter list
	// when the view (and thus the Instance) is destroyed.
	new InteractionFilter(_view.data(), _view.data(), [
		weak = base::make_weak(this)
	] {
		if (const auto strong = weak.get()
				; strong && strong->_interactionHandler) {
			strong->_interactionHandler();
		}
	});

	addScript(QWebChannelScript());
	addScript(ExternalBridgeScript());

	setOpaqueBg(config.opaqueBg);

	if (_mode == WindowMode::External) {
		if (config.windowStyle == WindowStyle::Frameless) {
			_view->setWindowFlag(Qt::FramelessWindowHint);
		}
		if (!config.initialSize.isEmpty()) {
			_view->resize(config.initialSize);
		}
		// External-window close handling and CSD dragging are not yet wired
		// for the QtWebEngine backend; bot/payments/IV panels use Embedded.
	}

	return true;
}

void Instance::addScript(const QString &source) {
	if (source.isEmpty()) {
		return;
	}
	auto script = QWebEngineScript();
	script.setSourceCode(source);
	script.setInjectionPoint(QWebEngineScript::DocumentCreation);
	script.setWorldId(kWorldId);
	script.setRunsOnSubFrames(false);
	_page->scripts().insert(script);
}

void Instance::navigate(std::string url) {
	_page->load(QUrl(QString::fromStdString(url)));
}

void Instance::navigateToData(std::string id) {
	if (!startDataServer()) {
		return;
	}
	navigate(dataDomain() + id);
}

void Instance::reload() {
	_page->triggerAction(QWebEnginePage::ReloadAndBypassCache);
}

void Instance::init(std::string js) {
	addScript(QString::fromStdString(js));
}

void Instance::eval(std::string js) {
	_page->runJavaScript(QString::fromStdString(js), kWorldId);
}

void Instance::focus() {
	if (_view) {
		_view->setFocus();
		_view->activateWindow();
	}
}

void Instance::setInteractionHandler(Fn<void()> handler) {
	_interactionHandler = std::move(handler);
}

void Instance::setOpaqueBg(QColor opaqueBg) {
	if (_page) {
		_page->setBackgroundColor(opaqueBg);
	}
}

void Instance::resize(int width, int height) {
	if (_widget) {
		_widget->resize(width, height);
	}
}

void Instance::setFullscreen(bool fullscreen) {
	if (_mode != WindowMode::External || !_view) {
		return;
	}
	if (fullscreen) {
		_view->showFullScreen();
	} else {
		_view->showNormal();
	}
}

QWidget *Instance::widget() {
	return _widget.get();
}

void Instance::refreshNavigationHistoryState() {
	updateHistoryStates();
}

auto Instance::navigationHistoryState()
-> rpl::producer<NavigationHistoryState> {
	return _navigationHistoryState.value();
}

ZoomController *Instance::zoomController() {
	return _zoom ? &*_zoom : nullptr;
}

void Instance::updateHistoryStates() {
	if (!_page) {
		return;
	}
	const auto history = _page->history();
	_navigationHistoryState = NavigationHistoryState{
		.url = _page->url().toString().toStdString(),
		.title = _page->title().toStdString(),
		.canGoBack = history->canGoBack(),
		.canGoForward = history->canGoForward(),
	};
}

std::string Instance::dataDomain() const {
	if (!_dataPort) {
		return std::string();
	}
	return std::format("http://{}:{}/", kDataHost, _dataPort);
}

// https://bugs.webkit.org/show_bug.cgi?id=146351
// The localhost data server is shared with the WebKitGTK backend; basic auth
// keeps page content from reaching it.
bool Instance::startDataServer() {
	if (_dataServer) {
		return true;
	}

	_dataPassword = QUuid::createUuid()
		.toString(QUuid::WithoutBraces)
		.toStdString();
	_dataServer.emplace(
		QByteArray(_dataPassword.c_str()),
		[=](
				QTcpSocket *socket,
				const QByteArray &id,
				const ::base::flat_map<QByteArray, QByteArray> &headers,
				const std::shared_ptr<HttpServer::Guard> &guard) {
			if (!_dataRequestHandler) {
				return;
			}
			const auto resourceId = id.toStdString();
			auto prepared = DataRequest{
				.id = resourceId,
			};
			const auto getHeader = [&](const QByteArray &key) {
				const auto it = headers.find(key);
				return it != headers.end() ? it->second : QByteArray();
			};
			const auto rangeHeader = getHeader("Range");
			if (!rangeHeader.isEmpty()) {
				ParseRangeHeaderFor(prepared, rangeHeader.toStdString());
			}
			const auto requestedOffset = prepared.offset;
			const auto requestedLimit = prepared.limit;
			prepared.done = crl::guard(socket, [=](DataResponse resolved) {
				dataRequest(
					std::move(resolved),
					socket,
					resourceId,
					requestedOffset,
					requestedLimit,
					false,
					guard);
			});
			_dataRequestHandler(prepared);
		});

	if (!_dataServer->listen(QHostAddress::LocalHost)) {
		LOG(("WebView Error: %1").arg(_dataServer->errorString()));
		_dataServer.reset();
		return false;
	}
	_dataPort = _dataServer->serverPort();
	return true;
}

void Instance::dataRequest(
		DataResponse resolved,
		QTcpSocket *socket,
		const std::string &resourceId,
		std::int64_t requestedOffset,
		std::int64_t requestedLimit,
		bool headersWritten,
		const std::shared_ptr<HttpServer::Guard> &guard) {
	auto &stream = resolved.stream;
	if (!stream) {
		return;
	}
	const auto length = stream->size();
	Assert(length > 0);

	const auto offset = resolved.streamOffset;
	if (requestedOffset >= offset + length || offset > requestedOffset) {
		return;
	}

	auto bytes = QByteArray();
	bytes.resize(length);
	const auto read = stream->read(bytes.data(), length);
	Assert(read == length);

	const auto useOffset = (requestedOffset - offset);
	const auto useLength = (requestedLimit > 0)
		? std::min(requestedLimit, (length - useOffset))
		: (length - useOffset);

#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
	bytes.slice(useOffset, useLength);
#else // Qt >= 6.8.0
	bytes = std::move(bytes.mid(useOffset, useLength));
#endif // Qt < 6.8.0

	const auto total = resolved.totalSize ? resolved.totalSize : length;
	const auto partial = (requestedOffset > 0) || (requestedLimit > 0);
	if (requestedLimit <= 0) {
		requestedLimit = (total - requestedOffset);
	}

	if (!headersWritten) {
		socket->write("HTTP/1.1 ");
		socket->write(partial ? "206 Partial Content\r\n" : "200 OK\r\n");

		const auto mime = QByteArray(stream->mime());
		socket->write("Content-Type: " + mime + "\r\n");
		socket->write("Accept-Ranges: bytes\r\n");
		socket->write("Cache-Control: no-store\r\n");
		socket->write("Content-Length: "
			+ QByteArray::number(requestedLimit)
			+ "\r\n");

		if (partial) {
			socket->write("Content-Range: bytes "
				+ QByteArray::number(requestedOffset)
				+ '-'
				+ QByteArray::number(requestedOffset + requestedLimit - 1)
				+ '/'
				+ QByteArray::number(total)
				+ "\r\n");
		}

		socket->write("\r\n");
		headersWritten = true;
	}

	socket->write(bytes);
	if (requestedLimit == useLength) {
		return;
	}

	requestedOffset += useLength;
	requestedLimit -= useLength;

	_dataRequestHandler({
		.id = resourceId,
		.offset = requestedOffset,
		.limit = requestedLimit,
		.done = crl::guard(socket, [=](DataResponse resolved) {
			dataRequest(
				std::move(resolved),
				socket,
				resourceId,
				requestedOffset,
				requestedLimit,
				headersWritten,
				guard);
		}),
	});
}

} // namespace

Bridge::Bridge(QObject *parent, Fn<void(std::string)> handler)
: QObject(parent)
, _handler(std::move(handler)) {
}

void Bridge::invoke(const QString &message) {
	if (message.size() > kMaxScriptMessageBytes) {
		return;
	} else if (_handler) {
		_handler(message.toStdString());
	}
}

Available Availability() {
	return Available{
		.customSchemeRequests = true,
		.customRangeRequests = true,
		.customReferer = true,
	};
}

std::unique_ptr<Interface> CreateInstance(Config config) {
	if (!Supported()) {
		return nullptr;
	}
	auto result = std::make_unique<Instance>();
	if (!result->create(std::move(config))) {
		return nullptr;
	}
	return result;
}

bool SeparateStorageIdSupported() {
	return true;
}

void RegisterStartupHook() {
	// Recommended by Qt WebEngine when the application creates OpenGL contexts.
	QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
}

} // namespace Webview::QtWebEngine
