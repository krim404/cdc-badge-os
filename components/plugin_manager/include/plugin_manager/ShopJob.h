/**
 * \file ShopJob.h
 * \brief Parts shared by the on-badge download catalogs (plugin shop,
 *        language download): the catalog source stored in NVS, the job
 *        outcome, and the job base that loads a catalog over HTTPS and
 *        downloads catalog files into staged files.
 *
 * A job needs a WiFi connection that is up already and holds it until the job
 * ends. The HTTPS transfers and the size and SHA-256 checks run on a worker
 * task (stack in PSRAM); every file system step runs on the main task in
 * process(). Every request validates the server certificate against the TLS
 * trust store and follows redirects only while they stay on https.
 *
 * Main task only, except where noted.
 */

#pragma once

#include "plugin_manager/ShopCatalog.h"
#include "cdc_core/Raii.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace cdc::plugin_manager {
class HttpDeadline;
}

namespace cdc::plugin_manager::shop {

/// Job phase. Catalog, Download and Confirm are busy.
enum class Phase : uint8_t { Idle, Catalog, Download, Confirm, Done, Failed };

/// Outcome of a start or of a finished job.
enum class Error : uint8_t {
    None,
    Busy,              ///< Another job runs.
    NoWifi,            ///< WiFi is not connected.
    MscActive,         ///< A USB host holds the plugin volume.
    NoMemory,
    Network,           ///< Connection, TLS or HTTP failure (see errorDetail()).
    CatalogInvalid,
    NotInCatalog,
    NoSpace,
    SizeMismatch,
    HashMismatch,
    ManifestInvalid,
    ManifestRejected,  ///< See errorDetail().
    ApiLevelMismatch,  ///< The manifest needs a host API level this firmware lacks; see errorDetail().
    Storage,           ///< Writing or committing a file failed.
    Declined,          ///< The user declined the install.
};

/// \return Short token of \p e for the serial shell, e.g. "hash_mismatch".
const char* errorToken(Error e);
/// \return Translated text of \p e for the UI.
const char* errorText(Error e);

/**
 * \brief Catalog source: an https base URL (isValidSource()) with a default.
 *        Another source is stored as given in one NVS key, which exists only
 *        while it differs from the default.
 */
class SourceSetting {
public:
    SourceSetting(const char* nvsNamespace, const char* nvsKey, std::string defaultSource);

    /// \return The source in use.
    std::string get() const;
    /// \return true while the source is the default.
    bool isDefault() const;
    /**
     * \brief Sets the source; NVS is written only when it changes.
     * \return false for an invalid source or an NVS failure.
     */
    bool set(const char* source);
    /// \brief Returns to the default source. \return false on an NVS failure.
    bool reset();

private:
    bool store(const char* source);

    const char* ns_;
    const char* key_;
    std::string default_;
};

/**
 * \brief Base of a catalog job: loads the catalog of a source, hands it to
 *        parseCatalog(), then runs install(), all on the worker task, and
 *        ends with finishJob() on the main task.
 */
class ShopJob {
public:
    ShopJob(const ShopJob&) = delete;
    ShopJob& operator=(const ShopJob&) = delete;

    /// \return The phase; any task.
    Phase phase() const { return phase_.load(std::memory_order_acquire); }
    /// \return true while a job runs; any task.
    bool busy() const;
    /// \return Outcome of the last finished job.
    Error error() const { return result_; }
    /// \return HTTP status or rejection detail of the last error, may be empty.
    const std::string& errorDetail() const { return detail_; }
    /// \return Name of the file being downloaded, e.g. "wasm"; any task.
    const char* fileLabel() const { return fileLabel_.load(); }
    /// \return Bytes of fileLabel() received; any task.
    uint32_t fileReceived() const { return fileReceived_.load(); }
    /// \return Catalog size of fileLabel(); any task.
    uint32_t fileSize() const { return fileSize_.load(); }

    /// \brief Main task, once per loop pass: runs the file system step the worker waits for.
    virtual void process();

protected:
    /// Statically allocated worker task: name, stack and control block.
    struct WorkerTask {
        const char* name;
        StackType_t* stack;
        uint32_t stackDepth;  ///< In StackType_t words.
        StaticTask_t* tcb;
    };

    explicit ShopJob(const WorkerTask& task) : task_(task) {}
    virtual ~ShopJob() = default;

    /**
     * \brief Starts a job on the catalog at \p catalogUrl: holds WiFi, calls
     *        resetJob() and wakes the worker.
     */
    Error begin(const std::string& catalogUrl);

    /// Main task: clears the state of the derived job before it starts.
    virtual void resetJob() = 0;
    /// Worker: parses the loaded catalog text of \p len bytes.
    virtual Error parseCatalog(const char* text, size_t len, const std::string& url) = 0;
    /// Worker: the job's work after the catalog; Error::None for a catalog-only job.
    virtual Error install() = 0;
    /// Main task: the job's last step; result_ holds the outcome.
    virtual void finishJob() = 0;

    /// Worker: runs \p step on the main task and waits for its result.
    bool onMain(const std::function<bool()>& step);
    /// Worker: runs \p step on the main task. \return Its result.
    Error runOnMain(const std::function<Error()>& step);
    /**
     * \brief Worker: downloads \p file into \p staged while checking its size
     *        and SHA-256. The file is written on the main task and refused
     *        while a USB host holds the volume.
     * \param label Name for fileLabel(), static storage.
     */
    Error download(const CatalogFile& file, const std::string& staged, const char* label);
    /// \brief Sets the phase; any task.
    void setPhase(Phase p) { phase_.store(p, std::memory_order_release); }

    /**
     * \brief Worker or a main step the worker waits for: the download chunk
     *        buffer of kChunkBytes, allocated on first use and freed when the
     *        job ends.
     * \return nullptr when out of memory.
     */
    uint8_t* chunk();

    /// Bytes of the chunk() buffer.
    static constexpr size_t kChunkBytes = 16u * 1024u;

    Error result_ = Error::None;
    std::string detail_;

private:
    static void workerEntry(void* arg);
    void runJob();
    Error loadCatalog();
    void noteHttpStatus(int status);
    void finish();

    WorkerTask task_;
    TaskHandle_t worker_ = nullptr;
    std::atomic<Phase> phase_{Phase::Idle};
    std::atomic<const std::function<bool()>*> step_{nullptr};
    std::atomic<const char*> fileLabel_{""};
    std::atomic<uint32_t> fileReceived_{0};
    std::atomic<uint32_t> fileSize_{0};
    bool stepOk_ = false;
    bool heldWifi_ = false;
    std::string catalogUrl_;
    cdc::core::PsramUniquePtr<uint8_t> chunk_;
    std::shared_ptr<HttpDeadline> deadline_;  ///< Time limit of the running transfer.
    size_t chunkLen_ = 0;
    cdc::core::FilePtr file_;  ///< Staged file being written.
};

}  // namespace cdc::plugin_manager::shop
