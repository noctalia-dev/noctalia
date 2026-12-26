#pragma once

#include "ui/palette.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class Button;
class Flex;
class InputArea;
class ColorPicker;
class Label;
class Node;
class PixelStreamView;
class Renderer;
class DragDropController;
enum class FontWeight : int;

namespace ui {

  struct UiTreeNode;

  // Maps a declarative UiTreeNode tree onto a retained tree of lib/ui/controls/.
  // The single place plugin UI intent becomes controls: plugin code never sees a
  // Node. Diffs against the previous tree: children matched by `key` when set,
  // else by position+type; a matched control is updated in place, a mismatch
  // replaces the subtree. Mutates the scene graph, so callers must run it in the
  // Layout phase (e.g. from a doLayout hook).
  class UiTreeReconciler {
  public:
    // A control callback fired by user interaction. `fn` is the plugin-global
    // function name from the callback prop (e.g. button onClick = "openDetails").
    // `arg1`/`arg2` carry the control's value as strings (toggle "true"/"false",
    // slider "0.5", input text, select index + text); empty for value-less
    // callbacks like button clicks. onHover sends state in `arg1` and the node's
    // `key` in `arg2`, so one handler can serve a whole keyed list. `coalesce`
    // is set for high-frequency streams (slider drag, input typing) where only
    // the latest value matters; `coalesceKey` groups callbacks that must
    // supersede one another in order (a graph's pointer move and pointer
    // leave), and defaults to `fn` when empty.
    struct ControlCallback {
      struct PointerContext {
        float x = 0.0F;
        float y = 0.0F;
        std::uint32_t serial = 0;
        std::uint32_t time = 0;
      };

      explicit ControlCallback(
          std::string fnName, std::string firstArg = {}, std::string secondArg = {}, bool coalesceStream = false,
          std::string coalesceStreamKey = {}
      )
          : fn(std::move(fnName)), arg1(std::move(firstArg)), arg2(std::move(secondArg)), coalesce(coalesceStream),
            coalesceKey(std::move(coalesceStreamKey)) {}

      std::string fn;
      std::string arg1;
      std::string arg2;
      bool coalesce = false;
      std::string coalesceKey;
      std::optional<PointerContext> pointerContext;
    };
    using CallbackSink = std::function<void(const ControlCallback& callback)>;
    // Resolves a tree-supplied path (e.g. image source) to an absolute path.
    using PathResolver = std::function<std::string(const std::string& path)>;
    // Turns a clipboard history entry id (ui.image clipboardEntry) into a decodable image source, a data: URI
    // decrypted in memory, or nullopt when history is disabled or the entry is gone or not an image.
    using ClipboardImageResolver = std::function<std::optional<std::string>(const std::string& entryId)>;
    // Receives the input area of a freshly created control whose `focus` prop
    // is true. The host decides how (and whether) to grant keyboard focus.
    using FocusRequestSink = std::function<void(InputArea* area)>;

    UiTreeReconciler();
    ~UiTreeReconciler();

    UiTreeReconciler(const UiTreeReconciler&) = delete;
    UiTreeReconciler& operator=(const UiTreeReconciler&) = delete;

    void setCallbackSink(CallbackSink sink) { m_sink = std::move(sink); }
    void setPathResolver(PathResolver resolver) { m_resolver = std::move(resolver); }
    void setClipboardImageResolver(ClipboardImageResolver resolver) { m_clipboardImageResolver = std::move(resolver); }
    void setFocusRequestSink(FocusRequestSink sink) { m_focusSink = std::move(sink); }
    // Content scale multiplied into size-like props (gaps, sizes, radii).
    void setScale(float scale);
    // Additional multiplier applied only to text sizes.
    void setFontScale(float scale);
    // Host text defaults for label/glyph props the tree leaves unset, so
    // declarative text matches the host's imperative text (e.g. the bar's
    // per-widget font family/weight). Empty family = renderer-global font.
    void setTextDefaults(std::string fontFamily, FontWeight fontWeight) {
      m_defaultFontFamily = std::move(fontFamily);
      m_defaultFontWeight = fontWeight;
    }
    // Host colors for labels and glyphs whose tree nodes leave color unset.
    void setColorDefaults(const ColorSpec& labelColor, const ColorSpec& glyphColor) {
      m_defaultLabelColor = labelColor;
      m_defaultGlyphColor = glyphColor;
    }
    // Compact control chrome for space-tight hosts (bar widgets): buttons drop
    // the settings-tier min-height/padding and hug their content instead.
    void setCompactControls(bool compact) { m_compactControls = compact; }
    void setDragDropEnabled(bool enabled);
    void setDragDropOverlayRoot(Node* root);
    // Abort an in-progress drag (preview removed, source restored, no drop
    // callback) while keeping the retained tree and overlay wiring. For a host
    // that is about to discard or hide its tree without tearing the scene down.
    void cancelDragDrop();

    // Reconciles `tree` as the single child of `host`. Props are (re)applied on
    // every call; setters are change-checked, and the scale may differ between
    // passes. Returns true when the retained structure changed.
    bool reconcile(Flex& host, const UiTreeNode& tree, Renderer& renderer);

    // Drops all retained slot state. Call when the host tree was destroyed and
    // rebuilt out from under the reconciler (e.g. a panel whose scene is torn
    // down on close and recreated on the next open); the retained Node* would
    // otherwise dangle. The next reconcile() rebuilds from scratch.
    void reset();

  private:
    struct Slot;

    bool
    syncChildren(Node& parent, std::vector<Slot>& slots, const std::vector<UiTreeNode>& desired, Renderer& renderer);
    void applyProps(Slot& slot, const UiTreeNode& desired, Renderer& renderer);
    // Text props shared by ui.label and ui.fillLabel (everything but maxLines).
    void applyLabelProps(Label& label, const UiTreeNode& desired);
    // The object form of a button's (or segmented option's) `glyph`: a ui.glyph
    // node (name, size, rotation) or a ui.image node (path, width, height,
    // rotation) takes the glyph slot, replacing the previous occupant.
    void applyButtonGlyphNode(Button& button, const UiTreeNode& glyphNode, float defaultGlyphSize, Renderer& renderer);
    // onClick/onHover wiring shared by the InputArea-wrapped controls
    // (row/column/box/image).
    void syncWrapperCallbacks(Slot& slot, const UiTreeNode& desired, Node* node);
    // Hover is state the plugin mirrors, so every "true" owes a "false". The
    // dispatcher only delivers leave to areas still in the scene, so the
    // reconciler tracks which node is reporting hover and closes it itself when
    // that node is dropped, rewired, or reset away.
    void openHover(const std::string& name, const std::string& key, const Node* owner);
    void closeHover();
    void releaseHover(const Node* owner);
    bool subtreeOwnsHover(const Slot& slot) const;
    // Graph pointer tracking (onPointerMove/onPointerLeave) wiring, wired as one
    // unit so both edges of a graph's pointer session share a coalescing stream.
    void syncGraphPointerCallbacks(Slot& slot, const UiTreeNode& desired, Node* node);
    // A pointer session is state the plugin mirrors, so every entered graph owes
    // a leave. Same reason as hover: the dispatcher only delivers leave to areas
    // still in the scene, so the reconciler ends the session itself when the
    // graph is dropped, rewired, or reset away.
    void openPointer(const Node* owner, std::string leaveCallback, std::string streamKey);
    void closePointer();
    void releasePointer(const Node* owner);
    // Ends the owner's pointer session without delivering its leave/cancel callback (a drag that
    // finished normally).
    void endPointer(const Node* owner);
    // ui.pixelStream pointer and keyboard wiring. A left drag is a pointer session, so the
    // view's onPointerCancel is the session's closing callback.
    void syncPixelStreamCallbacks(Slot& slot, const UiTreeNode& desired, PixelStreamView& view);
    // ui.colorPicker props. `value` is applied only when it differs from the shown color.
    void applyColorPickerProps(Slot& slot, const UiTreeNode& desired, ColorPicker& picker);
    bool subtreeOwnsPointer(const Slot& slot) const;
    [[nodiscard]] std::unique_ptr<Node> createControl(const UiTreeNode& desired);
    // Scroll revealKey. Runs after the scroll's children reconcile, since the key
    // names one of them.
    void syncScrollReveal(Slot& slot, const UiTreeNode& desired);
    static const Slot* findKeyedSlot(const std::vector<Slot>& slots, const std::string& key);

    CallbackSink m_sink;
    PathResolver m_resolver;
    ClipboardImageResolver m_clipboardImageResolver;
    FocusRequestSink m_focusSink;
    float m_scale = 1.0F;
    float m_fontScale = 1.0F;
    std::string m_defaultFontFamily;
    FontWeight m_defaultFontWeight; // initialized in the ctor (opaque enum here)
    ColorSpec m_defaultLabelColor = colorSpecFromRole(ColorRole::OnSurface);
    ColorSpec m_defaultGlyphColor = colorSpecFromRole(ColorRole::OnSurface);
    bool m_compactControls = false;
    bool m_dragDropEnabled = false;
    // The node currently reporting hover, with the callback and key it opened
    // with. Null owner when nothing is hovered. The owner is only ever compared,
    // never dereferenced: it identifies the slot whose hover is open.
    std::string m_hoveredCallback;
    std::string m_hoveredKey;
    const Node* m_hoveredOwner = nullptr;
    // The graph reporting pointer position, with the leave callback and
    // coalescing stream its wiring opened with. Compared, never dereferenced.
    std::string m_pointerLeaveCallback;
    std::string m_pointerStreamKey;
    const Node* m_pointerOwner = nullptr;
    // Source of per-graph coalescing stream keys. Monotonic so a rebuilt or
    // rewired graph never inherits a stream that still has an event queued.
    std::uint64_t m_pointerStreamSeq = 0;
    std::unique_ptr<DragDropController> m_dragDropController;
    std::vector<Slot> m_rootSlots;
  };

} // namespace ui
