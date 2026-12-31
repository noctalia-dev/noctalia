#pragma once

#include "config/config_limits.h"
#include "core/text_clipboard.h"
#include "security/storage_key_provider.h"
#include "shell/wayland/clipboard_thumbnailer.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <poll.h>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct wl_registry;
struct wl_seat;

enum class ClipboardPersistenceState {
  Opening,
  Ready,
  Unavailable,
  Cancelled,
  DeniedOrLocked,
  MissingKey,
  RecoveryRequired,
  BackendError,
};

struct ClipboardEntry {
  std::string storageId;
  std::string payloadPath;
  std::vector<std::string> mimeTypes;
  std::string dataMimeType;
  std::vector<std::uint8_t> data;
  std::size_t byteSize = 0;
  bool payloadLoaded = true;
  std::string textPreview;
  std::chrono::system_clock::time_point capturedAt;
  std::chrono::steady_clock::time_point timestamp;
  bool pinned = false;

  bool isImage() const;
};

// Identifies clipboard bytes without holding them.
struct ClipboardFingerprint {
  std::size_t byteSize = 0;
  std::size_t hash = 0;

  static ClipboardFingerprint of(const std::vector<std::uint8_t>& data);
  bool operator==(const ClipboardFingerprint&) const = default;
};

struct DataControlOps {
  const char* managerInterfaceName = nullptr;

  void* (*bindManager)(wl_registry* registry, std::uint32_t name, std::uint32_t version) = nullptr;
  void (*destroyManager)(void* manager) = nullptr;

  void* (*getDataDevice)(void* manager, wl_seat* seat) = nullptr;
  void (*destroyDevice)(void* device) = nullptr;
  int (*addDeviceListener)(void* device, const void* listener, void* data) = nullptr;

  void* (*createDataSource)(void* manager) = nullptr;
  void (*destroySource)(void* source) = nullptr;
  int (*addSourceListener)(void* source, const void* listener, void* data) = nullptr;
  void (*sourceOffer)(void* source, const char* mimeType) = nullptr;

  void (*deviceSetSelection)(void* device, void* source) = nullptr;

  void (*destroyOffer)(void* offer) = nullptr;
  int (*addOfferListener)(void* offer, const void* listener, void* data) = nullptr;
  void (*offerReceive)(void* offer, const char* mimeType, int fd) = nullptr;
};

const DataControlOps* extDataControlOps();
const DataControlOps* wlrDataControlOps();

class ClipboardService : public TextClipboard {
public:
  using ChangeCallback = std::function<void()>;

  explicit ClipboardService(security::StorageKeyProvider& storageKeyProvider);
  ~ClipboardService() override;

  ClipboardService(const ClipboardService&) = delete;
  ClipboardService& operator=(const ClipboardService&) = delete;

  bool bind(void* manager, const DataControlOps* ops, wl_seat* seat);
  void cleanup();

  bool isAvailable() const noexcept;
  const std::deque<ClipboardEntry>& history() const noexcept;
  std::uint64_t changeSerial() const noexcept;
  ClipboardPersistenceState persistenceState() const noexcept;
  bool persistenceMigrationPending() const noexcept;
  std::size_t addPollFds(std::vector<pollfd>& fds) const;
  // The poll source has to advertise an immediate timeout while this is set:
  // adoption is only flushed from dispatchPollEvents, and a NULL selection
  // leaves the service with no fd to wake on.
  bool hasPendingOrphanAdopt() const noexcept;

  void syncPersistence();
  void retryPersistence();
  [[nodiscard]] bool clearEncryptedPersistenceForRecovery();
  bool hasEncryptedPersistence() const;
  bool ensureEntryLoaded(std::size_t index);
  std::optional<std::string> imageDataUri(std::size_t index);
  struct ImageThumbnailLookup {
    const ClipboardThumbnailer::Thumbnail* thumbnail = nullptr;
    // False when the entry cannot use the thumbnailer (not a stored raster image); use imageDataUri() then.
    bool supported = false;
  };
  // Small list preview of a stored image, decoded off the main thread. While it is pending the result has
  // supported set and no thumbnail; the thumbnail-ready callback fires once it lands.
  ImageThumbnailLookup imageThumbnail(std::size_t index, int targetPx);
  void setThumbnailReadyCallback(std::function<void()> callback);
  std::optional<std::string> exportEntryForExternalTool(std::size_t index);
  void evictEntryPayload(std::size_t index);
  void evictAllPayloads();
  // TextClipboard implementation (used by UI controls for copy/paste). Reflects
  // the live selection, not history: a copy history declines to keep (password
  // hint, duplicate of a pin, blank or oversized text) is still what pastes.
  std::optional<std::string> clipboardText() override;
  void setClipboardText(std::string text) override;

  // When disabled, the live clipboard transport stays active (so basic
  // copy/paste keeps working) but history is neither accumulated nor persisted.
  void setHistoryRetentionEnabled(bool enabled);
  // When disabled, history is not saved between sessions: it lives in encrypted per-process files on tmpfs, sealed
  // with a key that only this process holds, and is removed on exit. Turning it off also deletes saved history.
  void setPersistenceEnabled(bool enabled);
  void setMaxHistoryEntries(std::size_t maxEntries);

  // A Wayland selection is served by the client that owns it, so it disappears
  // when that client exits. When enabled, the shell claims the selection back
  // with the payload it already read, keeping the last copied item pasteable.
  // This is about the live selection, not the stored history, so it applies
  // regardless of history retention.
  void setKeepFromClosedApps(bool enabled);

  // Test seam: the byte budget is a constant in production, and reaching it for
  // real would mean pushing hundreds of megabytes through the transport.
  void setMaxHistoryBytesForTesting(std::size_t maxBytes);

  bool copyText(std::string text);
  bool copyText(std::string text, const std::string& mimeType);
  bool copyImagePng(std::vector<std::uint8_t> png);
  bool copyEntry(const ClipboardEntry& entry);
  bool promoteEntry(std::size_t index);
  bool setEntryPinned(std::size_t index, bool pinned);
  bool removeHistoryEntry(std::size_t index);
  // Drops unpinned history entries holding bytes with this fingerprint, and clears the selection when
  // Noctalia still offers them. Returns true when anything was removed.
  bool forgetData(const ClipboardFingerprint& fingerprint);
  void clearUnpinnedHistory();
  void clearHistory();
  void setChangeCallback(ChangeCallback callback);
  void setPersistenceChangeCallback(ChangeCallback callback);
  void dispatchReadEvents(short revents);
  void dispatchPollEvents(const std::vector<pollfd>& fds, std::size_t startIdx, std::size_t count);

  // Protocol callback entrypoints used by the generated listeners.
  void handleDataOffer(void* offer);
  void handleOfferMimeType(void* offer, const char* mimeType);
  void handleSelection(void* offer);
  void handlePrimarySelection(void* offer);
  void handleDeviceFinished();
  void handleSourceSend(void* source, const char* mimeType, int fd);
  void handleSourceCancelled(void* source);

private:
  struct OfferState {
    void* offer = nullptr;
    std::vector<std::string> mimeTypes;
  };

  struct ActiveRead {
    int fd = -1;
    void* offer = nullptr;
    std::string mimeType;
    std::vector<std::uint8_t> buffer;
    std::vector<std::string> offeredMimeTypes;
    // Set for selections advertising a password-manager hint: the text is kept
    // for paste only, never in history or the backup used for adoption.
    bool sensitive = false;
  };

  struct OutgoingSource {
    void* source = nullptr;
    std::vector<std::string> mimeTypes;
    std::shared_ptr<const std::vector<std::uint8_t>> data;
  };

  // The payload of the current selection, kept so it can be re-offered when its
  // owner exits. Deliberately not subject to the history entry cap: an item too
  // large to store is still one the user expects to be able to paste.
  struct SelectionBackup {
    std::vector<std::string> mimeTypes;
    std::string dataMimeType;
    std::shared_ptr<const std::vector<std::uint8_t>> data;
  };

  struct ActiveWrite {
    int fd = -1;
    void* source = nullptr;
    std::shared_ptr<const std::vector<std::uint8_t>> data;
    std::size_t offset = 0;
  };

  const OfferState* findOffer(void* offer) const;
  OfferState* findOffer(void* offer);
  void destroyOffer(void* offer);
  void clearOffers();
  void cancelActiveRead();
  void cancelActiveWrites();
  bool startReceive(void* offer);
  void finishRead(bool discard);
  void setSelectionText(std::optional<std::string> text);
  void adoptOrphanedSelection();
  void flushPendingOrphanAdopt();
  static bool payloadLooksComplete(std::string_view mimeType, std::span<const std::uint8_t> data);
  void addToHistory(ClipboardEntry entry);
  std::size_t pinnedCount() const noexcept;
  void activatePersistenceKey(security::SecureKey key);
  void setPersistenceState(ClipboardPersistenceState state, bool migrationPending);
  [[nodiscard]] bool loadPersistedHistory();
  // `includeLegacy` also deletes unmigrated plaintext history.
  [[nodiscard]] bool removeStoredHistory(bool includeLegacy);
  [[nodiscard]] bool beginEphemeralStorage();
  void endEphemeralStorage();
  void loadAllPayloads();
  static std::string ephemeralRoot();
  static void removeStaleEphemeralDirectories();
  [[nodiscard]] bool loadEncryptedHistory();
  [[nodiscard]] bool migrateLegacyHistory();
  bool parseManifest(std::span<const std::uint8_t> contents, bool legacy, std::deque<ClipboardEntry>& entries) const;
  void mergePersistedHistory(std::deque<ClipboardEntry> entries);
  [[nodiscard]] bool removeLegacyStorage();
  bool persistHistory(bool force = false);
  void trimHistoryToBudget();
  [[nodiscard]] bool loadEntryPayload(ClipboardEntry& entry);
  [[nodiscard]] bool loadLegacyEntryPayload(ClipboardEntry& entry);
  static void evictPayloadData(ClipboardEntry& entry);
  // Saved history, regardless of the persistence setting.
  static std::string persistentDirectory();
  // Saved history, or this instance's throwaway directory while persistence is off.
  std::string stateDirectory() const;
  std::string manifestPath() const;
  std::string legacyManifestPath() const;
  std::string entriesDirectory() const;
  std::string payloadPathForId(std::string_view storageId) const;
  std::string legacyPayloadPathForId(std::string_view storageId) const;
  static bool isValidStorageId(std::string_view storageId);
  static std::string generateStorageId();
  std::string chooseMimeType(const OfferState& offer) const;
  static bool isTextMimeType(std::string_view mimeType);
  static std::vector<std::string> mimeTypesForPayload(const std::string& dataMimeType);
  static std::size_t maxEntryBytesFor(std::string_view mimeType);
  static bool isEmptyTextPayload(const std::vector<std::uint8_t>& data);
  static std::string buildTextPreview(const std::vector<std::uint8_t>& data);
  bool copyData(std::vector<std::string> mimeTypes, std::vector<std::uint8_t> data);
  bool copyData(std::vector<std::string> mimeTypes, std::shared_ptr<const std::vector<std::uint8_t>> data);
  bool queueOutgoingWrite(void* source, int fd, std::shared_ptr<const std::vector<std::uint8_t>> data);
  void dispatchWriteEvents(int fd, short revents);
  void drainOutgoingWrite(std::size_t index);
  void closeActiveWrite(std::size_t index);
  void notifyChanged() const;

  void* m_manager = nullptr;
  const DataControlOps* m_ops = nullptr;
  wl_seat* m_seat = nullptr;
  void* m_device = nullptr;

  std::vector<OfferState> m_offers;
  void* m_selectionOffer = nullptr;
  ActiveRead m_activeRead;
  std::vector<OutgoingSource> m_outgoingSources;
  std::vector<ActiveWrite> m_activeWrites;

  std::deque<ClipboardEntry> m_history;
  std::size_t m_historyBytes = 0;
  std::uint64_t m_changeSerial = 0;
  bool m_historyRetention = true;
  bool m_persistenceEnabled = true;
  std::string m_ephemeralDir; // this instance's throwaway directory while persistence is off
  bool m_keepFromClosedApps = true;
  bool m_pendingOrphanAdopt = false;
  std::size_t m_maxHistoryBytes;
  std::optional<SelectionBackup> m_selectionBackup;
  // Text of the live selection, or nullopt when it is empty or not text.
  std::optional<std::string> m_selectionText;
  std::size_t m_maxHistoryEntries = static_cast<std::size_t>(noctalia::config::kClipboardHistoryDefaultEntries);
  security::StorageKeyProvider& m_storageKeyProvider;
  std::optional<security::SecureKey> m_dataKey;
  ClipboardThumbnailer m_thumbnailer;
  ClipboardPersistenceState m_persistenceState = ClipboardPersistenceState::Opening;
  bool m_persistenceMigrationPending = false;
  ChangeCallback m_changeCallback;
  ChangeCallback m_persistenceChangeCallback;
};
