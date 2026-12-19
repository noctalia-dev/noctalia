#pragma once

#include "dbus/bluetooth/bluetooth_service.h"
#include "shell/bar/widget.h"

#include <string>

class Glyph;
class Label;
class ObexAgent;
struct wl_output;

class BluetoothWidget : public Widget {
public:
  struct Options {
    bool showLabel = false;
    bool hideWhenAdapterOff = false;
    bool hideWhenNoConnectedDevice = false;
    GlyphPosition glyphPosition = GlyphPosition::Before;
    bool peek = false;
    int peekDelayMs = kBarRevealDelayMs;
  };

  BluetoothWidget(BluetoothService* bluetooth, ObexAgent* obexAgent, wl_output* output, Options options);
  ~BluetoothWidget() override;

  void create() override;

private:
  void doLayout(Renderer& renderer, float containerWidth, float containerHeight) override;
  void doUpdate(Renderer& renderer) override;
  void syncState(Renderer& renderer);
  void syncWidgetVisibility(bool showWidget);

  BluetoothService* m_bluetooth = nullptr;
  ObexAgent* m_obexAgent = nullptr;
  int m_obexChangeToken = -1;
  // Last OBEX receiving percent (-1 = not receiving), for change detection.
  int m_lastObexPercent = -1;
  bool m_showLabel = false;
  bool m_hideWhenAdapterOff = false;
  bool m_hideWhenNoConnectedDevice = false;
  GlyphPosition m_glyphPosition = GlyphPosition::Before;
  Glyph* m_glyph = nullptr;
  Label* m_label = nullptr;
  BluetoothState m_lastState;
  bool m_haveLastState = false;
  int m_lastConnectedCount = -1;
  std::string m_lastConnectedAlias;
};
