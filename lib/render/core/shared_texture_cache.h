#pragma once

#include "core/poll_source.h"
#include "render/core/texture_handle.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class GlSharedContext;
class RenderBackend;
class TextureManager;
struct LoadedImageFile;

enum class SharedTextureKind : std::uint8_t {
  Color,
  // Single-channel texture built from the image's first channel.
  AlphaMask,
};

// Physical pixels a texture still has to cover where it is drawn. The cache halves the decoded image with a 2x2 box
// filter while the result stays at least this large on both axes: exactly the mip levels the GPU would generate and
// never sample for that coverage, so nothing on screen changes. An empty coverage keeps the full resolution, as do
// disabled mipmaps (the renderer then samples the base level directly, so dropping it would change pixels).
struct TextureCoverage {
  int width = 0;
  int height = 0;

  bool empty() const noexcept { return width <= 0 || height <= 0; }
  bool operator==(const TextureCoverage&) const = default;
};

struct SharedTextureRequest {
  std::string path;
  SharedTextureKind kind = SharedTextureKind::Color;
  TextureCoverage coverage;

  bool operator==(const SharedTextureRequest&) const = default;
};

// Opaque application identities, compared exactly. Change revision whenever the pixels, metadata or
// generation policy changes. Actual pixel dimensions and mipmap mode also distinguish entries.
struct PreparedTextureRequest {
  std::string source;
  std::string revision;
  bool mipmap = false;

  bool operator==(const PreparedTextureRequest&) const = default;
};

// Refcounted image residency for decoded paths or application-prepared immutable pixels. Path requests
// decode on a background thread; prepared requests reuse their provider's result. Uploads run from dispatch().
//
// With a shared EGL context every consumer shares one upload. Without one, each entry is uploaded into
// its consumer's RenderBackend; decoded/prepared CPU data can still be shared. Path entries of one file whose
// coverages reduce to the same size share a single texture.
class SharedTextureCache : public PollSource {
public:
  // A consumer's hold on one texture. Releases its reference when destroyed or reset. texture() stays invalid while
  // the image decodes, after a decode failure, and between a GPU reset and the re-upload that follows it.
  class Lease {
  public:
    Lease() = default;
    ~Lease();

    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;

    Lease(Lease&& other) noexcept;
    Lease& operator=(Lease&& other) noexcept;

    bool empty() const noexcept { return m_cache == nullptr; }
    TextureHandle texture() const;
    bool failed() const;
    // Re-targets the lease at another coverage. The current texture stays valid until the new one is uploaded, then
    // onChange fires; like every texture() change this happens from dispatch(), never inside this call.
    // Path leases only; prepared images have already been resized by their provider.
    void setCoverage(TextureCoverage coverage);
    // Retarget a prepared-image lease, keeping its ready texture until the replacement uploads.
    // Returns false for a path lease, invalid pixels/identity or an invalidated target.
    [[nodiscard]] bool setPreparedImage(PreparedTextureRequest request, std::shared_ptr<const LoadedImageFile> image);
    void reset();

  private:
    friend class SharedTextureCache;

    Lease(SharedTextureCache* cache, std::weak_ptr<void> lifetimeToken, std::uint64_t id);
    SharedTextureCache* liveCache() const;

    SharedTextureCache* m_cache = nullptr;
    std::weak_ptr<void> m_lifetimeToken;
    std::uint64_t m_id = 0;
  };

  SharedTextureCache();
  ~SharedTextureCache() override;

  SharedTextureCache(const SharedTextureCache&) = delete;
  SharedTextureCache& operator=(const SharedTextureCache&) = delete;

  void initialize(GlSharedContext* sharedGl);

  // Takes a reference on `request`. `backend` receives the upload when there is no shared context and is ignored
  // otherwise; it must outlive the lease. `onChange` runs on the main thread from dispatch() whenever the lease's
  // texture() or failed() changes. It never runs from inside acquire(), so callers can apply a texture that is
  // already resident right away. Returns an empty lease for an empty path or a missing non-shared backend.
  [[nodiscard]] Lease acquire(SharedTextureRequest request, RenderBackend* backend, std::function<void()> onChange);

  // Main thread only, outside Render. The provider has already decoded/resized these immutable
  // RGBA pixels. No decode, pixel copy, file I/O or upload runs here; dispatch() uploads once per key
  // and share group. The cache retains the shared pixels for GPU recovery until the last release.
  // Empty source/revision, malformed pixel buffers or a missing upload backend return an empty lease.
  [[nodiscard]] Lease acquirePrepared(
      PreparedTextureRequest request, std::shared_ptr<const LoadedImageFile> image, RenderBackend* backend,
      std::function<void()> onChange
  );
  // Retire every resident revision of this prepared source from dispatch(), notifying its leases.
  // Invalidated entries cannot be reacquired while held; use a new revision for replacement pixels.
  void invalidatePrepared(const std::string& source);
  // Prepared CPU payload bytes (deduplicated by payload address), and estimated GPU bytes including mip levels.
  std::size_t preparedBytes() const;
  std::size_t residentBytes() const;

  void abandonGpuResources() noexcept;
  // Queues a fresh decode for every entry that lost its texture in a GPU reset.
  void reloadResidentTextures();

  int pollTimeoutMs() const override { return -1; }
  void dispatch(const std::vector<pollfd>& fds, std::size_t startIdx) override;

protected:
  void doAddPollFds(std::vector<pollfd>& fds) override;

private:
  enum class EntryState : std::uint8_t {
    Loading,
    Ready,
    Failed,
  };

  struct EntryKey {
    SharedTextureRequest request;
    // Upload target without a shared context; null when the shared context owns the texture.
    RenderBackend* backend = nullptr;
    std::optional<PreparedTextureRequest> prepared;
    int preparedWidth = 0, preparedHeight = 0;

    bool operator==(const EntryKey&) const = default;
  };

  struct RequestHash {
    std::size_t operator()(const SharedTextureRequest& request) const noexcept;
  };

  struct EntryKeyHash {
    std::size_t operator()(const EntryKey& key) const noexcept;
  };

  struct Entry {
    TextureHandle handle;
    int refCount = 0;
    EntryState state = EntryState::Loading;
    std::shared_ptr<const LoadedImageFile> preparedPixels;
    std::uint64_t serial = 0;
    std::size_t residentBytes = 0;
    bool invalidated = false;
    bool mipmapped = false;
    bool queued = false;
    bool evictionQueued = false;
  };

  struct LeaseRecord {
    EntryKey key;
    // Coverage the lease is moving to; key keeps serving until this entry is uploaded.
    std::optional<EntryKey> pending;
    std::function<void()> onChange;
  };

  struct DecodedImage {
    // Every request of the batch that reduces to this size; they share one upload.
    std::vector<SharedTextureRequest> requests;
    std::vector<std::uint8_t> pixels;
    // RGBA16 instead of `pixels` for sources with more than 8 bits per channel.
    std::vector<std::uint16_t> pixels16;
    int width = 0;
    int height = 0;
    int sourceWidth = 0;
    int sourceHeight = 0;
    bool opaque = false;
    bool mipmap = false;
    bool failed = false;
  };

  struct PreparedWork {
    EntryKey key;
    std::uint64_t serial = 0;
  };

  void retainEntry(const EntryKey& key, std::shared_ptr<const LoadedImageFile> image = {});
  void releaseEntry(const EntryKey& key);
  void evictEntry(std::unordered_map<EntryKey, Entry, EntryKeyHash>::iterator it);
  void releaseLease(std::uint64_t id);
  const Entry* findLeaseEntry(std::uint64_t id) const;
  void setLeaseCoverage(std::uint64_t id, TextureCoverage coverage);
  bool
  setLeasePreparedImage(std::uint64_t id, PreparedTextureRequest request, std::shared_ptr<const LoadedImageFile> image);
  void retargetLease(
      std::uint64_t id, LeaseRecord& record, EntryKey target, std::shared_ptr<const LoadedImageFile> image = {}
  );
  static bool
  validPreparedImage(const PreparedTextureRequest& request, const std::shared_ptr<const LoadedImageFile>& image);
  void queuePrepared(const EntryKey& key, Entry& entry);
  // Promotes a lease's pending entry once it is uploaded, or drops it if it failed. True if texture() changed.
  bool resolvePending(LeaseRecord& record);
  static TextureCoverage effectiveCoverage(TextureCoverage coverage);

  void requestDecode(const SharedTextureRequest& request);
  void cancelDecodeIfUnused(const SharedTextureRequest& request);
  bool hasLoadingEntry(const SharedTextureRequest& request) const;
  void upload(const EntryKey& key, Entry& entry, const DecodedImage& image, std::vector<EntryKey>& changed);
  void uploadPixels(
      const EntryKey& key, Entry& entry, const std::uint8_t* pixels, int width, int height, int sourceWidth,
      int sourceHeight, bool opaque, bool mipmap, const std::uint16_t* pixels16 = nullptr
  );
  void unloadEntry(const EntryKey& key, Entry& entry);
  TextureManager* textureManagerFor(const EntryKey& key) const;
  // Binds a context that can reach `key`'s textures. False while the context is lost; the next
  // reloadResidentTextures() requeues whatever could not be uploaded.
  [[nodiscard]] bool makeCurrentFor(const EntryKey& key);

  void workerLoop();
  void pushResult(DecodedImage image);
  void signalMain();

  GlSharedContext* m_sharedGl = nullptr;
  std::unique_ptr<TextureManager> m_textureManager;
  int m_eventFd = -1;
  std::thread m_worker;
  std::atomic<bool> m_shutdown{false};

  mutable std::mutex m_queueMutex;
  std::condition_variable m_queueCv;
  std::deque<SharedTextureRequest> m_jobQueue;

  std::mutex m_resultMutex;
  std::deque<DecodedImage> m_results;

  // Main thread only state.
  // Requests queued or decoding; a result clears its request even when no entry wants it anymore.
  std::unordered_set<SharedTextureRequest, RequestHash> m_pendingDecodes;
  std::unordered_map<EntryKey, Entry, EntryKeyHash> m_entries;
  std::unordered_map<std::uint64_t, LeaseRecord> m_leases;
  // Leases whose pending coverage was already resident when set; dispatch() switches them.
  std::vector<std::uint64_t> m_deferredSwitches;
  // Resident shared-context entries whose refCount hit zero; swept at the end of dispatch() so
  // release-then-reacquire within one layout pass reuses the GPU texture without flickering.
  std::vector<EntryKey> m_deferredEvictions;
  std::vector<PreparedWork> m_preparedWork;
  std::uint64_t m_nextPreparedSerial = 0;
  std::uint64_t m_nextLeaseId = 0;
  std::shared_ptr<int> m_lifetimeToken = std::make_shared<int>(0);
};
