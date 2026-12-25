#include "plugin_manager/ShopJob.h"
#include "HttpDeadline.h"
#include "plugin_manager/PluginStorage.h"
#include "cdc_os_ui/WifiHandlers.h"
#include "cdc_hal/TlsTrust.h"
#include "cdc_ui/I18n.h"
#include "cdc_log.h"

#include "esp_http_client.h"
#include "nvs.h"

#include <cstdio>
#include <cstring>

namespace cdc::plugin_manager::shop {

namespace {

constexpr const char* TAG = "SHOP_JOB";

constexpr const char* kHttpsScheme = "https://";
constexpr const char* kUserAgent = "cdc-badge-os";
constexpr uint32_t kHttpTimeoutMs = 10000;
constexpr int64_t kTransferLimitUs = 3 * 60 * 1000 * 1000LL;  // one file, redirects included
constexpr int kHttpRxBufferBytes = 4096;
constexpr int kHttpTxBufferBytes = 1024;
constexpr int kMaxRedirects = 5;
constexpr size_t kUrlMaxLen = 512;

constexpr UBaseType_t kWorkerPriority = 5;

bool isRedirect(int status)
{
    return status == HttpStatus_MovedPermanently || status == HttpStatus_Found ||
           status == HttpStatus_SeeOther || status == HttpStatus_TemporaryRedirect ||
           status == HttpStatus_PermanentRedirect;
}

/**
 * \brief One HTTPS GET with certificate validation against the TLS trust
 *        store. Redirects are followed while they stay on https. The whole
 *        transfer ends after kTransferLimitUs.
 */
class HttpsGet {
public:
    HttpsGet(const std::string& url, HttpDeadline& deadline) : deadline_(deadline)
    {
        esp_http_client_config_t cfg{};
        cfg.url = url.c_str();
        cfg.method = HTTP_METHOD_GET;
        cfg.timeout_ms = static_cast<int>(kHttpTimeoutMs);
        cfg.crt_bundle_attach = hal::attachTlsTrust;
        cfg.disable_auto_redirect = true;
        cfg.buffer_size = kHttpRxBufferBytes;
        cfg.buffer_size_tx = kHttpTxBufferBytes;
        if (url.compare(0, std::strlen(kHttpsScheme), kHttpsScheme) == 0) h_ = esp_http_client_init(&cfg);
        deadlineUs_ = esp_timer_get_time() + kTransferLimitUs;
        armed_ = h_ && deadline_.arm(h_, deadlineUs_);
    }

    ~HttpsGet()
    {
        if (!h_) return;
        deadline_.disarm();
        esp_http_client_close(h_);
        esp_http_client_cleanup(h_);
    }

    HttpsGet(const HttpsGet&) = delete;
    HttpsGet& operator=(const HttpsGet&) = delete;

    /**
     * \brief Sends the request and reads the headers.
     * \return true on status 200; otherwise status() holds the last status or 0.
     */
    bool open()
    {
        if (!armed_ || esp_http_client_set_header(h_, "User-Agent", kUserAgent) != ESP_OK) return false;
        for (int hop = 0; hop <= kMaxRedirects && !expired(); ++hop) {
            if (esp_http_client_open(h_, 0) != ESP_OK) return false;
            if (esp_http_client_fetch_headers(h_) < 0) return false;
            status_ = esp_http_client_get_status_code(h_);
            if (status_ == HttpStatus_Ok) return true;
            if (!isRedirect(status_) || esp_http_client_set_redirection(h_) != ESP_OK) return false;
            char next[kUrlMaxLen];
            if (esp_http_client_get_url(h_, next, sizeof(next)) != ESP_OK ||
                std::strncmp(next, kHttpsScheme, std::strlen(kHttpsScheme)) != 0) {
                LOG_W(TAG, "redirect refused");
                return false;
            }
            esp_http_client_close(h_);
        }
        return false;
    }

    /// \return Bytes read, 0 at the end of the body, < 0 on an error.
    int read(uint8_t* buf, size_t len)
    {
        if (expired()) return -1;
        return esp_http_client_read(h_, reinterpret_cast<char*>(buf), static_cast<int>(len));
    }

    int status() const { return status_; }

private:
    bool expired() const { return esp_timer_get_time() >= deadlineUs_; }

    HttpDeadline& deadline_;
    int64_t deadlineUs_ = 0;
    bool armed_ = false;
    esp_http_client_handle_t h_ = nullptr;
    int status_ = 0;
};

/**
 * \brief The one WiFi step of a job: it runs on a connection that is up
 *        already and holds it until the job ends.
 */
bool holdWifi()
{
    auto& wifi = ui::WifiHandlers::instance();
    return wifi.isConnected() && wifi.acquire();
}

}  // namespace

const char* errorToken(Error e)
{
    switch (e) {
        case Error::None:             return "ok";
        case Error::Busy:             return "busy";
        case Error::NoWifi:           return "no_wifi";
        case Error::MscActive:        return "msc_active";
        case Error::NoMemory:         return "no_mem";
        case Error::Network:          return "network";
        case Error::CatalogInvalid:   return "catalog_invalid";
        case Error::NotInCatalog:     return "not_in_catalog";
        case Error::NoSpace:          return "no_space";
        case Error::SizeMismatch:     return "size_mismatch";
        case Error::HashMismatch:     return "hash_mismatch";
        case Error::ManifestInvalid:  return "manifest_invalid";
        case Error::ManifestRejected: return "manifest_rejected";
        case Error::ApiLevelMismatch: return "api_level";
        case Error::Storage:          return "write_failed";
        case Error::Declined:         return "declined";
    }
    return "unknown";
}

const char* errorText(Error e)
{
    switch (e) {
        case Error::None:             return ui::tr("core.shop_installed");
        case Error::Busy:             return ui::tr("core.shop_err_busy");
        case Error::NoWifi:           return ui::tr("core.shop_err_wifi");
        case Error::MscActive:        return ui::tr("core.shop_err_msc");
        case Error::NoMemory:         return ui::tr("core.shop_err_mem");
        case Error::Network:          return ui::tr("core.shop_err_network");
        case Error::CatalogInvalid:   return ui::tr("core.shop_err_catalog");
        case Error::NotInCatalog:     return ui::tr("core.shop_err_missing");
        case Error::NoSpace:          return ui::tr("core.shop_err_space");
        case Error::SizeMismatch:     return ui::tr("core.shop_err_size");
        case Error::HashMismatch:     return ui::tr("core.shop_err_hash");
        case Error::ManifestInvalid:  return ui::tr("core.plugin_err_manifest");
        case Error::ManifestRejected: return ui::tr("core.plugin_err_caps");
        case Error::ApiLevelMismatch: return ui::tr("core.shop_err_api");
        case Error::Storage:          return ui::tr("core.shop_err_storage");
        case Error::Declined:         return ui::tr("core.shop_cancelled");
    }
    return ui::tr("core.failed");
}

SourceSetting::SourceSetting(const char* nvsNamespace, const char* nvsKey, std::string defaultSource)
    : ns_(nvsNamespace), key_(nvsKey), default_(std::move(defaultSource))
{
}

std::string SourceSetting::get() const
{
    core::NvsScope nvs(ns_, NVS_READONLY);
    char buf[kSourceMaxLen + 1];
    size_t len = sizeof(buf);
    if (nvs.status() == ESP_OK && nvs_get_str(nvs, key_, buf, &len) == ESP_OK && isValidSource(buf)) {
        return buf;
    }
    return default_;
}

bool SourceSetting::isDefault() const
{
    return get() == default_;
}

bool SourceSetting::set(const char* source)
{
    if (!isValidSource(source)) return false;
    if (get() == source) return true;
    return store(default_ == source ? nullptr : source);
}

bool SourceSetting::reset()
{
    return isDefault() || store(nullptr);
}

/// Writes \p source to NVS, or erases the key for nullptr.
bool SourceSetting::store(const char* source)
{
    core::NvsScope nvs(ns_, NVS_READWRITE);
    if (nvs.status() != ESP_OK) return false;
    esp_err_t err = source ? nvs_set_str(nvs, key_, source) : nvs_erase_key(nvs, key_);
    if (err == ESP_ERR_NVS_NOT_FOUND && !source) err = ESP_OK;
    return err == ESP_OK && nvs.commit() == ESP_OK;
}

bool ShopJob::busy() const
{
    const Phase p = phase();
    return p == Phase::Catalog || p == Phase::Download || p == Phase::Confirm;
}

Error ShopJob::begin(const std::string& catalogUrl)
{
    if (busy()) return Error::Busy;
    if (catalogUrl.empty()) return Error::CatalogInvalid;
    if (!holdWifi()) return Error::NoWifi;
    heldWifi_ = true;
    if (!deadline_) deadline_ = std::make_shared<HttpDeadline>();
    if (!worker_) {
        worker_ = xTaskCreateStatic(&ShopJob::workerEntry, task_.name, task_.stackDepth, this,
                                    kWorkerPriority, task_.stack, task_.tcb);
    }
    if (!worker_) {
        ui::WifiHandlers::instance().release();
        heldWifi_ = false;
        return Error::NoMemory;
    }
    catalogUrl_ = catalogUrl;
    detail_.clear();
    result_ = Error::None;
    fileLabel_.store("");
    fileReceived_.store(0);
    fileSize_.store(0);
    resetJob();
    setPhase(Phase::Catalog);
    xTaskNotifyGive(worker_);
    return Error::None;
}

void ShopJob::workerEntry(void* arg)
{
    auto* self = static_cast<ShopJob*>(arg);
    for (;;) {
        ulTaskNotifyTake(pdFALSE, portMAX_DELAY);
        self->runJob();
    }
}

/// Worker: one job, then the last step on the main task.
void ShopJob::runJob()
{
    Error err = loadCatalog();
    if (err == Error::None) err = install();
    chunk_.reset();
    result_ = err;
    (void)onMain([this] {  // finish() always succeeds
        finish();
        return true;
    });
}

bool ShopJob::onMain(const std::function<bool()>& step)
{
    step_.store(&step, std::memory_order_release);
    ulTaskNotifyTake(pdFALSE, portMAX_DELAY);
    return stepOk_;
}

Error ShopJob::runOnMain(const std::function<Error()>& step)
{
    Error err = Error::None;
    (void)onMain([&step, &err] {  // the outcome is err
        err = step();
        return err == Error::None;
    });
    return err;
}

uint8_t* ShopJob::chunk()
{
    if (!chunk_) chunk_ = core::psramAlloc<uint8_t>(kChunkBytes);
    return chunk_.get();
}

Error ShopJob::loadCatalog()
{
    auto buf = core::psramAlloc<char>(kCatalogMaxBytes + 1);
    if (!buf) return Error::NoMemory;
    HttpsGet get(catalogUrl_, *deadline_);
    if (!get.open()) {
        noteHttpStatus(get.status());
        return Error::Network;
    }
    size_t len = 0;
    for (;;) {
        const int n = get.read(reinterpret_cast<uint8_t*>(buf.get()) + len, kCatalogMaxBytes + 1 - len);
        if (n < 0) return Error::Network;
        if (n == 0) break;
        len += static_cast<size_t>(n);
        if (len > kCatalogMaxBytes) return Error::CatalogInvalid;
    }
    return parseCatalog(buf.get(), len, catalogUrl_);
}

Error ShopJob::download(const CatalogFile& file, const std::string& staged, const char* label)
{
    fileLabel_.store(label);
    fileSize_.store(file.size);
    fileReceived_.store(0);
    uint8_t* buf = chunk();
    if (!buf) return Error::NoMemory;

    HttpsGet get(file.url, *deadline_);
    if (!get.open()) {
        noteHttpStatus(get.status());
        return Error::Network;
    }
    const bool opened = onMain([this, &staged] {
        if (PluginStorage::hostActive()) return false;
        file_ = core::openFile(staged.c_str(), "wb");
        return static_cast<bool>(file_);
    });
    if (!opened) return Error::Storage;
    const std::function<bool()> writeChunk = [this, buf] {
        return file_ && std::fwrite(buf, 1, chunkLen_, file_.get()) == chunkLen_;
    };
    FileVerifier verifier(file);
    bool end = false;
    while (!end) {
        size_t len = 0;
        while (len < kChunkBytes) {
            const int n = get.read(buf + len, kChunkBytes - len);
            if (n < 0) return Error::Network;
            if (n == 0) {
                end = true;
                break;
            }
            len += static_cast<size_t>(n);
        }
        if (len == 0) break;
        if (!verifier.update(buf, len)) return Error::SizeMismatch;
        chunkLen_ = len;
        if (!onMain(writeChunk)) return Error::Storage;
        fileReceived_.store(verifier.received());
    }
    if (!onMain([this] { return core::closeFile(file_); })) return Error::Storage;
    switch (verifier.finish()) {
        case FileVerifier::Result::Ok:           return Error::None;
        case FileVerifier::Result::SizeMismatch: return Error::SizeMismatch;
        case FileVerifier::Result::HashMismatch: return Error::HashMismatch;
    }
    return Error::HashMismatch;
}

/// Worker: keeps the HTTP status of a failed request as the error detail.
void ShopJob::noteHttpStatus(int status)
{
    if (status != 0) detail_ = "HTTP " + std::to_string(status);
}

void ShopJob::process()
{
    const std::function<bool()>* step = step_.load(std::memory_order_acquire);
    if (!step) return;
    stepOk_ = (*step)();
    step_.store(nullptr, std::memory_order_relaxed);
    xTaskNotifyGive(worker_);
}

/// Main task: ends the job and releases WiFi.
void ShopJob::finish()
{
    file_.reset();
    finishJob();
    if (heldWifi_) {
        ui::WifiHandlers::instance().release();
        heldWifi_ = false;
    }
    setPhase(result_ == Error::None ? Phase::Done : Phase::Failed);
}

}  // namespace cdc::plugin_manager::shop
