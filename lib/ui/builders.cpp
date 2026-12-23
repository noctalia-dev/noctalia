#include "ui/builders.h"

#include "ui/controls/scroll_view.h"

#include <utility>

namespace ui {

  namespace {

    template <typename Control, typename Props> void applyNodeProps(Control& control, const Props& props) {
      if (props.width.has_value() || props.height.has_value()) {
        control.setSize(props.width.value_or(control.width()), props.height.value_or(control.height()));
      }
      if (props.flexGrow.has_value()) {
        control.setFlexGrow(*props.flexGrow);
      }
      if (props.opacity.has_value()) {
        control.setOpacity(*props.opacity);
      }
      if (props.visible.has_value()) {
        control.setVisible(*props.visible);
      }
      if (props.participatesInLayout.has_value()) {
        control.setParticipatesInLayout(*props.participatesInLayout);
      }
    }

    template <typename Props> void applyFlexProps(Flex& flex, FlexDirection direction, const Props& props) {
      flex.setDirection(direction);
      if (props.align.has_value()) {
        flex.setAlign(*props.align);
      }
      if (props.justify.has_value()) {
        flex.setJustify(*props.justify);
      }
      if (props.wrap.has_value()) {
        flex.setWrap(*props.wrap);
      }
      if (props.gap.has_value()) {
        flex.setGap(*props.gap);
      }
      if (props.padding.has_value() || props.paddingV.has_value() || props.paddingH.has_value()) {
        const float all = props.padding.value_or(0.0F);
        flex.setPadding(props.paddingV.value_or(all), props.paddingH.value_or(all));
      }
      if (props.fill.has_value()) {
        flex.setFill(*props.fill);
      }
      if (props.styleRadius.has_value()) {
        flex.setStyleRadius(*props.styleRadius, props.styleRadiusScale.value_or(1.0F));
      } else if (props.radius.has_value()) {
        flex.setRadius(*props.radius);
      }
      if (props.border.has_value()) {
        flex.setBorder(*props.border, props.borderWidth.value_or(1.0F));
      }
      if (props.minWidth.has_value()) {
        flex.setMinWidth(*props.minWidth);
      }
      if (props.minHeight.has_value()) {
        flex.setMinHeight(*props.minHeight);
      }
      if (props.maxWidth.has_value()) {
        flex.setMaxWidth(*props.maxWidth);
      }
      if (props.maxHeight.has_value()) {
        flex.setMaxHeight(*props.maxHeight);
      }
      if (props.widthPolicy.has_value()) {
        flex.setWidthPolicy(*props.widthPolicy);
      }
      if (props.heightPolicy.has_value()) {
        flex.setHeightPolicy(*props.heightPolicy);
      }
      if (props.fillWidth.has_value()) {
        flex.setFillWidth(*props.fillWidth);
      }
      if (props.fillHeight.has_value()) {
        flex.setFillHeight(*props.fillHeight);
      }
      if (props.clipChildren.has_value()) {
        flex.setClipChildren(*props.clipChildren);
      }
      applyNodeProps(flex, props);
    }

    template <typename Control, typename Props> void applySceneNodeProps(Control& control, const Props& props) {
      if (props.x.has_value() || props.y.has_value()) {
        control.setPosition(props.x.value_or(control.x()), props.y.value_or(control.y()));
      }
      if (props.frameWidth.has_value() || props.frameHeight.has_value()) {
        control.setFrameSize(props.frameWidth.value_or(control.width()), props.frameHeight.value_or(control.height()));
      }
      if (props.zIndex.has_value()) {
        control.setZIndex(*props.zIndex);
      }
      if (props.hitTestVisible.has_value()) {
        control.setHitTestVisible(*props.hitTestVisible);
      }
      if (props.animationManager != nullptr) {
        control.setAnimationManager(props.animationManager);
      }
    }

    void applyLabelProps(Label& label, LabelProps& props) {
      if (props.fontSize.has_value()) {
        label.setFontSize(*props.fontSize);
      }
      if (props.fontFamily.has_value()) {
        label.setFontFamily(std::move(*props.fontFamily));
      }
      if (props.fontFeatures.has_value()) {
        label.setFontFeatures(std::move(*props.fontFeatures));
      }
      if (props.color.has_value()) {
        label.setColor(*props.color);
      }
      if (props.minWidth.has_value()) {
        label.setMinWidth(*props.minWidth);
      }
      if (props.maxWidth.has_value()) {
        label.setMaxWidth(*props.maxWidth);
      }
      if (props.maxLines.has_value()) {
        label.setMaxLines(*props.maxLines);
      }
      if (props.fontWeight.has_value()) {
        label.setFontWeight(*props.fontWeight);
      }
      if (props.textAlign.has_value()) {
        label.setTextAlign(*props.textAlign);
      }
      if (props.ellipsize.has_value()) {
        label.setEllipsize(*props.ellipsize);
      }
      if (props.baselineMode.has_value()) {
        label.setBaselineMode(*props.baselineMode);
      }
      if (props.autoScroll.has_value()) {
        label.setAutoScroll(*props.autoScroll);
      }
      if (props.autoScrollSpeed.has_value()) {
        label.setAutoScrollSpeed(*props.autoScrollSpeed);
      }
      if (props.autoScrollOnlyWhenHovered.has_value()) {
        label.setAutoScrollOnlyWhenHovered(*props.autoScrollOnlyWhenHovered);
      }
    }
  } // namespace

  std::unique_ptr<Flex> flex(FlexDirection direction, const FlexProps& props) {
    auto flex = std::make_unique<Flex>();
    applyFlexProps(*flex, direction, props);
    if (props.configure) {
      props.configure(*flex);
    }
    if (props.out != nullptr) {
      *props.out = flex.get();
    }
    return flex;
  }

  std::unique_ptr<Node> node(NodeProps props) {
    auto control = std::make_unique<Node>();
    if (props.clipChildren.has_value()) {
      control->setClipChildren(*props.clipChildren);
    }
    applyNodeProps(*control, props);
    applySceneNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<InputArea> inputArea(InputAreaProps props) {
    auto control = std::make_unique<InputArea>();
    if (props.acceptedButtons.has_value()) {
      control->setAcceptedButtons(*props.acceptedButtons);
    }
    if (props.cursorShape.has_value()) {
      control->setCursorShape(*props.cursorShape);
    }
    if (props.propagateEvents.has_value()) {
      control->setPropagateEvents(*props.propagateEvents);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.hitShape.has_value()) {
      control->setHitShape(*props.hitShape);
    }
    if (props.focusable.has_value()) {
      control->setFocusable(*props.focusable);
    }
    if (props.tabStop.has_value()) {
      control->setTabStop(*props.tabStop);
    }
    if (props.textInputClient != nullptr) {
      control->setTextInputClient(props.textInputClient);
    }
    if (props.tooltip.has_value()) {
      control->setTooltip(std::move(*props.tooltip));
    }
    if (props.tooltipRows.has_value()) {
      control->setTooltip(std::move(*props.tooltipRows));
    }
    if (props.tooltipProvider) {
      control->setTooltipProvider(
          std::move(props.tooltipProvider), props.tooltipRefreshInterval.value_or(std::chrono::milliseconds{})
      );
    }
    if (props.tooltipPlacement.has_value()) {
      control->setTooltipPlacement(*props.tooltipPlacement);
    }
    if (props.tooltipAnchorInsets.has_value()) {
      control->setTooltipAnchorInsets(*props.tooltipAnchorInsets);
    }
    if (props.onEnter) {
      control->setOnEnter(std::move(props.onEnter));
    }
    if (props.onLeave) {
      control->setOnLeave(std::move(props.onLeave));
    }
    if (props.onMotion) {
      control->setOnMotion(std::move(props.onMotion));
    }
    if (props.onPress) {
      control->setOnPress(std::move(props.onPress));
    }
    if (props.onClick) {
      control->setOnClick(std::move(props.onClick));
    }
    if (props.onAxis) {
      control->setOnAxis(std::move(props.onAxis));
    }
    if (props.onAxisHandler) {
      control->setOnAxisHandler(std::move(props.onAxisHandler));
    }
    if (props.onKeyDown) {
      control->setOnKeyDown(std::move(props.onKeyDown));
    }
    if (props.onKeyUp) {
      control->setOnKeyUp(std::move(props.onKeyUp));
    }
    if (props.onFocusGain) {
      control->setOnFocusGain(std::move(props.onFocusGain));
    }
    if (props.onFocusLoss) {
      control->setOnFocusLoss(std::move(props.onFocusLoss));
    }
    if (props.clipChildren.has_value()) {
      control->setClipChildren(*props.clipChildren);
    }
    applyNodeProps(*control, props);
    applySceneNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Input> input(InputProps props) {
    auto control = std::make_unique<Input>();
    if (props.value.has_value()) {
      control->setValue(*props.value);
    }
    if (props.placeholder.has_value()) {
      control->setPlaceholder(*props.placeholder);
    }
    if (props.fontSize.has_value()) {
      control->setFontSize(*props.fontSize);
    }
    if (props.controlHeight.has_value()) {
      control->setControlHeight(*props.controlHeight);
    }
    if (props.horizontalPadding.has_value()) {
      control->setHorizontalPadding(*props.horizontalPadding);
    }
    if (props.clearButtonEnabled.has_value()) {
      control->setClearButtonEnabled(*props.clearButtonEnabled);
    }
    if (props.passwordMode.has_value()) {
      control->setPasswordMode(*props.passwordMode);
    }
    if (props.revealButtonEnabled.has_value()) {
      control->setRevealButtonEnabled(*props.revealButtonEnabled);
    }
    if (props.invalid.has_value()) {
      control->setInvalid(*props.invalid);
    }
    if (props.frameVisible.has_value()) {
      control->setFrameVisible(*props.frameVisible);
    }
    if (props.embeddedOnSolidPrimary.has_value()) {
      control->setEmbeddedOnSolidPrimary(*props.embeddedOnSolidPrimary);
    }
    if (props.fontWeight.has_value()) {
      control->setFontWeight(*props.fontWeight);
    }
    if (props.minLayoutWidth.has_value()) {
      control->setMinLayoutWidth(*props.minLayoutWidth);
    }
    if (props.textAlign.has_value()) {
      control->setTextAlign(*props.textAlign);
    }
    if (props.onChange) {
      control->setOnChange(std::move(props.onChange));
    }
    if (props.onSubmit) {
      control->setOnSubmit(std::move(props.onSubmit));
    }
    if (props.onKeyEvent) {
      control->setOnKeyEvent(std::move(props.onKeyEvent));
    }
    if (props.onFocusLoss) {
      control->setOnFocusLoss(std::move(props.onFocusLoss));
    }
    if (props.onRevealToggled) {
      control->setOnRevealToggled(std::move(props.onRevealToggled));
    }
    if (props.submitOnFocusLoss.has_value()) {
      control->setSubmitOnFocusLoss(*props.submitOnFocusLoss);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.surfaceOpacity.has_value()) {
      control->setSurfaceOpacity(*props.surfaceOpacity);
    }
    if (props.surfaceRole.has_value()) {
      control->setSurfaceRole(*props.surfaceRole);
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Button> button(ButtonProps props) {
    auto control = std::make_unique<Button>();
    if (props.text.has_value()) {
      control->setText(*props.text);
    }
    if (props.glyph.has_value()) {
      control->setGlyph(*props.glyph);
    }
    if (props.fontSize.has_value()) {
      control->setFontSize(*props.fontSize);
    }
    if (props.glyphSize.has_value()) {
      control->setGlyphSize(*props.glyphSize);
    }
    if (props.controlHeight.has_value()) {
      control->setControlHeight(*props.controlHeight);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.selected.has_value()) {
      control->setSelected(*props.selected);
    }
    if (props.contentAlign.has_value()) {
      control->setContentAlign(*props.contentAlign);
    }
    if (props.variant.has_value()) {
      control->setVariant(*props.variant);
    }
    if (props.customPalette.has_value()) {
      control->setCustomPalette(*props.customPalette);
    }
    if (props.surfaceOpacity.has_value()) {
      control->setSurfaceOpacity(*props.surfaceOpacity);
    }
    if (props.onClick) {
      control->setOnClick(std::move(props.onClick));
    }
    if (props.onRightClick) {
      control->setOnRightClick(std::move(props.onRightClick));
    }
    if (props.onPress) {
      control->setOnPress(std::move(props.onPress));
    }
    if (props.onMotion) {
      control->setOnMotion(std::move(props.onMotion));
    }
    if (props.onPointerMotion) {
      control->setOnPointerMotion(std::move(props.onPointerMotion));
    }
    if (props.onEnter) {
      control->setOnEnter(std::move(props.onEnter));
    }
    if (props.onLeave) {
      control->setOnLeave(std::move(props.onLeave));
    }
    if (props.badge.has_value()) {
      control->setBadge(*props.badge);
    }
    if (props.badgeFontSize.has_value()) {
      control->setBadgeFontSize(*props.badgeFontSize);
    }
    if (props.tooltip.has_value()) {
      control->setTooltip(*props.tooltip);
    }
    if (props.minWidth.has_value()) {
      control->setMinWidth(*props.minWidth);
    }
    if (props.minHeight.has_value()) {
      control->setMinHeight(*props.minHeight);
    }
    if (props.maxWidth.has_value()) {
      control->setMaxWidth(*props.maxWidth);
    }
    if (props.maxHeight.has_value()) {
      control->setMaxHeight(*props.maxHeight);
    }
    if (props.padding.has_value()
        || props.paddingV.has_value()
        || props.paddingH.has_value()
        || props.paddingTop.has_value()
        || props.paddingRight.has_value()
        || props.paddingBottom.has_value()
        || props.paddingLeft.has_value()) {
      const float allPadding = props.padding.value_or(0.0F);
      const float verticalPadding = props.paddingV.value_or(allPadding);
      const float horizontalPadding = props.paddingH.value_or(allPadding);
      control->setPadding(
          props.paddingTop.value_or(verticalPadding), props.paddingRight.value_or(horizontalPadding),
          props.paddingBottom.value_or(verticalPadding), props.paddingLeft.value_or(horizontalPadding)
      );
    }
    if (props.gap.has_value()) {
      control->setGap(*props.gap);
    }
    if (props.styleRadius.has_value()) {
      control->setStyleRadius(*props.styleRadius, props.styleRadiusScale.value_or(1.0F));
    } else if (props.radius.has_value()) {
      control->setRadius(*props.radius);
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.followsCloseButtons) {
      control->setFollowsCloseButtons(true);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Label> label(LabelProps props) {
    auto control = std::make_unique<Label>();
    if (props.text.has_value()) {
      control->setText(*props.text);
    }
    applyLabelProps(*control, props);
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<SelectableLabel> selectableLabel(SelectableLabelProps props) {
    auto control = std::make_unique<SelectableLabel>();
    auto& label = control->label();
    if (props.label.text.has_value()) {
      control->setText(*props.label.text);
    }
    applyLabelProps(label, props.label);
    applyNodeProps(*control, props.label);
    if (props.label.configure) {
      props.label.configure(label);
    }
    if (props.label.out != nullptr) {
      *props.label.out = &label;
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Box> box(BoxProps props) {
    auto control = std::make_unique<Box>();
    if (props.cardStyleScale.has_value()) {
      control->setCardStyle(*props.cardStyleScale, props.cardStyleFillOpacity.value_or(1.0F));
    }
    if (props.fill.has_value()) {
      control->setFill(*props.fill);
    }
    if (props.border.has_value()) {
      control->setBorder(*props.border, props.borderWidth.value_or(1.0F));
    }
    if (props.styleRadius.has_value()) {
      control->setStyleRadius(*props.styleRadius, props.styleRadiusScale.value_or(1.0F));
    } else if (props.radius.has_value()) {
      control->setRadius(*props.radius);
    }
    if (props.softness.has_value()) {
      control->setSoftness(*props.softness);
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Glyph> glyph(GlyphProps props) {
    auto control = std::make_unique<Glyph>();
    if (props.glyph.has_value()) {
      control->setGlyph(*props.glyph);
    }
    if (props.codepoint.has_value()) {
      control->setCodepoint(*props.codepoint);
    }
    if (props.glyphSize.has_value()) {
      control->setGlyphSize(*props.glyphSize);
    }
    if (props.color.has_value()) {
      control->setColor(*props.color);
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Separator> separator(SeparatorProps props) {
    auto control = std::make_unique<Separator>();
    if (props.color.has_value()) {
      control->setColor(*props.color);
    }
    if (props.thickness.has_value()) {
      control->setThickness(*props.thickness);
    }
    if (props.spacing.has_value()) {
      control->setSpacing(*props.spacing);
    }
    if (props.orientation.has_value()) {
      control->setOrientation(*props.orientation);
    }
    if (props.gradientEdges.has_value()) {
      control->setGradientEdges(*props.gradientEdges);
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Select> select(SelectProps props) {
    auto control = std::make_unique<Select>();
    if (props.options.has_value()) {
      control->setOptions(std::move(*props.options));
    }
    if (props.selectedIndex.has_value()) {
      control->setSelectedIndex(*props.selectedIndex);
    }
    if (props.clearSelection.value_or(false)) {
      control->clearSelection();
    }
    if (props.placeholder.has_value()) {
      control->setPlaceholder(*props.placeholder);
    }
    if (props.fontSize.has_value()) {
      control->setFontSize(*props.fontSize);
    }
    if (props.controlHeight.has_value()) {
      control->setControlHeight(*props.controlHeight);
    }
    if (props.horizontalPadding.has_value()) {
      control->setHorizontalPadding(*props.horizontalPadding);
    }
    if (props.glyphSize.has_value()) {
      control->setGlyphSize(*props.glyphSize);
    }
    if (props.optionIndicators.has_value()) {
      control->setOptionIndicators(std::move(*props.optionIndicators));
    }
    if (props.colorSwatchPreviews.has_value()) {
      control->setColorSwatchPreviews(std::move(*props.colorSwatchPreviews));
    }
    if (props.notifyOnReselect.has_value()) {
      control->setNotifyOnReselect(*props.notifyOnReselect);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.surfaceOpacity.has_value()) {
      control->setSurfaceOpacity(*props.surfaceOpacity);
    }
    if (props.onSelectionChanged) {
      control->setOnSelectionChanged(std::move(props.onSelectionChanged));
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Slider> slider(SliderProps props) {
    auto control = std::make_unique<Slider>();
    if (props.minValue.has_value() || props.maxValue.has_value()) {
      control->setRange(props.minValue.value_or(control->minValue()), props.maxValue.value_or(control->maxValue()));
    }
    if (props.step.has_value()) {
      control->setStep(*props.step);
    }
    if (props.value.has_value()) {
      control->setValue(*props.value);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.trackHeight.has_value()) {
      control->setTrackHeight(*props.trackHeight);
    }
    if (props.thumbSize.has_value()) {
      control->setThumbSize(*props.thumbSize);
    }
    if (props.controlHeight.has_value()) {
      control->setControlHeight(*props.controlHeight);
    }
    if (props.wheelAdjustEnabled.has_value()) {
      control->setWheelAdjustEnabled(*props.wheelAdjustEnabled);
    }
    if (props.onValueChanged) {
      control->setOnValueChanged(std::move(props.onValueChanged));
    }
    if (props.onDragEnd) {
      control->setOnDragEnd(std::move(props.onDragEnd));
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<RangeSlider> rangeSlider(RangeSliderProps props) {
    auto control = std::make_unique<RangeSlider>();
    if (props.minValue.has_value() || props.maxValue.has_value()) {
      control->setRange(props.minValue.value_or(control->minValue()), props.maxValue.value_or(control->maxValue()));
    }
    if (props.step.has_value()) {
      control->setStep(*props.step);
    }
    if (props.lowValue.has_value() || props.highValue.has_value()) {
      control->setValues(props.lowValue.value_or(control->lowValue()), props.highValue.value_or(control->highValue()));
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.trackHeight.has_value()) {
      control->setTrackHeight(*props.trackHeight);
    }
    if (props.thumbSize.has_value()) {
      control->setThumbSize(*props.thumbSize);
    }
    if (props.controlHeight.has_value()) {
      control->setControlHeight(*props.controlHeight);
    }
    if (props.onLowChanged) {
      control->setOnLowChanged(std::move(props.onLowChanged));
    }
    if (props.onHighChanged) {
      control->setOnHighChanged(std::move(props.onHighChanged));
    }
    if (props.onDragEnd) {
      control->setOnDragEnd(std::move(props.onDragEnd));
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Segmented> segmented(SegmentedProps props) {
    auto control = std::make_unique<Segmented>();
    if (props.fontSize.has_value()) {
      control->setFontSize(*props.fontSize);
    }
    if (props.scale.has_value()) {
      control->setScale(*props.scale);
    }
    if (props.compact.has_value()) {
      control->setCompact(*props.compact);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.surfaceOpacity.has_value()) {
      control->setSurfaceOpacity(*props.surfaceOpacity);
    }
    if (props.surfaceRole.has_value()) {
      control->setSurfaceRole(*props.surfaceRole);
    }
    if (props.equalSegmentWidths.has_value()) {
      control->setEqualSegmentWidths(*props.equalSegmentWidths);
    }
    if (props.options.has_value()) {
      std::size_t index = 0;
      for (const auto& option : *props.options) {
        control->addOption(option.label, option.glyph);
        if (!option.tooltip.empty()) {
          control->setOptionTooltip(index, option.tooltip);
        }
        ++index;
      }
    }
    if (props.selectedIndex.has_value()) {
      control->setSelectedIndex(*props.selectedIndex);
    }
    if (props.onChange) {
      control->setOnChange(std::move(props.onChange));
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<ScrollView> scrollView(ScrollViewProps props) {
    auto control = std::make_unique<ScrollView>();
    if (props.orientation.has_value()) {
      control->setOrientation(*props.orientation);
    }
    if (props.contentScale.has_value()) {
      control->setContentScale(*props.contentScale);
    }
    if (props.state != nullptr) {
      control->bindState(props.state);
    }
    if (props.scrollbarVisible.has_value()) {
      control->setScrollbarVisible(*props.scrollbarVisible);
    }
    if (props.viewportPaddingH.has_value()) {
      control->setViewportPaddingH(*props.viewportPaddingH);
    }
    if (props.viewportPaddingV.has_value()) {
      control->setViewportPaddingV(*props.viewportPaddingV);
    }
    if (props.fill.has_value()) {
      control->setFill(*props.fill);
    }
    if (props.styleRadius.has_value()) {
      control->setStyleRadius(*props.styleRadius, props.styleRadiusScale.value_or(1.0F));
    } else if (props.radius.has_value()) {
      control->setRadius(*props.radius);
    }
    if (props.softness.has_value()) {
      control->setSoftness(*props.softness);
    }
    if (props.minWidth.has_value()) {
      control->setMinWidth(*props.minWidth);
    }
    if (props.minHeight.has_value()) {
      control->setMinHeight(*props.minHeight);
    }
    if (props.fillWidth.has_value()) {
      control->setFillWidth(*props.fillWidth);
    }
    if (props.fillHeight.has_value()) {
      control->setFillHeight(*props.fillHeight);
    }
    if (props.onScrollChanged) {
      control->setOnScrollChanged(std::move(props.onScrollChanged));
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<VirtualGridView> virtualGridView(VirtualGridViewProps props) {
    auto control = std::make_unique<VirtualGridView>();
    if (props.contentScale.has_value()) {
      control->setScale(*props.contentScale);
    }
    if (props.columns.has_value()) {
      control->setColumns(*props.columns);
    }
    if (props.minCellWidth.has_value()) {
      control->setMinCellWidth(*props.minCellWidth);
    }
    if (props.cellHeight.has_value()) {
      control->setCellHeight(*props.cellHeight);
    }
    if (props.squareCells.has_value()) {
      control->setSquareCells(*props.squareCells);
    }
    if (props.columnGap.has_value()) {
      control->setColumnGap(*props.columnGap);
    }
    if (props.rowGap.has_value()) {
      control->setRowGap(*props.rowGap);
    }
    if (props.overscanRows.has_value()) {
      control->setOverscanRows(*props.overscanRows);
    }
    if (props.itemCursorShape.has_value()) {
      control->setItemCursorShape(*props.itemCursorShape);
    }
    if (props.scrollbarVisible.has_value()) {
      control->scrollView().setScrollbarVisible(*props.scrollbarVisible);
    }
    if (props.scrollCardStyleScale.has_value()) {
      control->scrollView().setCardStyle(*props.scrollCardStyleScale);
    }
    if (props.state != nullptr) {
      control->bindScrollState(props.state);
    }
    if (props.adapter != nullptr) {
      control->setAdapter(props.adapter);
    }
    applyNodeProps(*control, props);
    if (props.onSelectionChanged) {
      control->setOnSelectionChanged(std::move(props.onSelectionChanged));
    }
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<VirtualListView> virtualListView(VirtualListViewProps props) {
    auto control = std::make_unique<VirtualListView>();
    if (props.contentScale.has_value()) {
      control->setContentScale(*props.contentScale);
    }
    if (props.itemGap.has_value()) {
      control->setItemGap(*props.itemGap);
    }
    if (props.overscanItems.has_value()) {
      control->setOverscanItems(*props.overscanItems);
    }
    if (props.state != nullptr) {
      control->bindScrollState(props.state);
    }
    if (props.adapter != nullptr) {
      control->setAdapter(props.adapter);
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Toggle> toggle(ToggleProps props) {
    auto control = std::make_unique<Toggle>();
    if (props.scale.has_value()) {
      control->setScale(*props.scale);
    }
    if (props.toggleSize.has_value()) {
      control->setToggleSize(*props.toggleSize);
    }
    if (props.checkedImmediate.has_value()) {
      control->setCheckedImmediate(*props.checkedImmediate);
    } else if (props.checked.has_value()) {
      control->setChecked(*props.checked);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.onChange) {
      control->setOnChange(std::move(props.onChange));
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Checkbox> checkbox(CheckboxProps props) {
    auto control = std::make_unique<Checkbox>();
    if (props.checked.has_value()) {
      control->setChecked(*props.checked);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.scale.has_value()) {
      control->setScale(*props.scale);
    }
    if (props.checkedFill.has_value() || props.checkedBorder.has_value() || props.checkedGlyph.has_value()) {
      control->setCheckedColors(props.checkedFill, props.checkedBorder, props.checkedGlyph);
    }
    if (props.onChange) {
      control->setOnChange(std::move(props.onChange));
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<RadioButton> radioButton(RadioButtonProps props) {
    auto control = std::make_unique<RadioButton>();
    if (props.scale.has_value()) {
      control->setScale(*props.scale);
    }
    if (props.checked.has_value()) {
      control->setChecked(*props.checked);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.onChange) {
      control->setOnChange(std::move(props.onChange));
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Stepper> stepper(StepperProps props) {
    auto control = std::make_unique<Stepper>();
    if (props.scale.has_value()) {
      control->setScale(*props.scale);
    }
    if (props.minValue.has_value() || props.maxValue.has_value()) {
      control->setRange(props.minValue.value_or(control->minValue()), props.maxValue.value_or(control->maxValue()));
    }
    if (props.step.has_value()) {
      control->setStep(*props.step);
    }
    if (props.valueSuffix.has_value()) {
      control->setValueSuffix(std::move(*props.valueSuffix));
    }
    if (props.value.has_value()) {
      control->setValue(*props.value);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.surfaceOpacity.has_value()) {
      control->setSurfaceOpacity(*props.surfaceOpacity);
    }
    if (props.onValueChanged) {
      control->setOnValueChanged(std::move(props.onValueChanged));
    }
    if (props.onValueCommitted) {
      control->setOnValueCommitted(std::move(props.onValueCommitted));
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<KeybindRecorder> keybindRecorder(KeybindRecorderProps props) {
    auto control = std::make_unique<KeybindRecorder>();
    if (props.scale.has_value()) {
      control->setScale(*props.scale);
    }
    if (props.chord.has_value()) {
      control->setChord(props.chord);
    }
    if (props.unsetPlaceholder.has_value()) {
      control->setUnsetPlaceholder(*props.unsetPlaceholder);
    }
    if (props.recordingPlaceholder.has_value()) {
      control->setRecordingPlaceholder(*props.recordingPlaceholder);
    }
    if (props.modifierPolicy.has_value()) {
      control->setModifierPolicy(*props.modifierPolicy);
    }
    if (props.enabled.has_value()) {
      control->setEnabled(*props.enabled);
    }
    if (props.onCommit) {
      control->setOnCommit(std::move(props.onCommit));
    }
    if (props.onReject) {
      control->setOnReject(std::move(props.onReject));
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Spinner> spinner(SpinnerProps props) {
    auto control = std::make_unique<Spinner>();
    if (props.color.has_value()) {
      control->setColor(*props.color);
    }
    if (props.spinnerSize.has_value()) {
      control->setSpinnerSize(*props.spinnerSize);
    }
    if (props.thickness.has_value()) {
      control->setThickness(*props.thickness);
    }
    if (props.spinning.has_value()) {
      if (*props.spinning) {
        control->start();
      } else {
        control->stop();
      }
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<ProgressBar> progressBar(ProgressBarProps props) {
    auto control = std::make_unique<ProgressBar>();
    if (props.fill.has_value()) {
      control->setFill(*props.fill);
    }
    if (props.track.has_value()) {
      control->setTrack(*props.track);
    }
    if (props.styleRadius.has_value()) {
      control->setStyleRadius(*props.styleRadius, props.styleRadiusScale.value_or(1.0F));
    } else if (props.radius.has_value()) {
      control->setRadius(*props.radius);
    }
    if (props.softness.has_value()) {
      control->setSoftness(*props.softness);
    }
    if (props.orientation.has_value()) {
      control->setOrientation(*props.orientation);
    }
    if (props.progress.has_value()) {
      control->setProgress(*props.progress);
    }
    applyNodeProps(*control, props);
    if (props.configure) {
      props.configure(*control);
    }
    if (props.out != nullptr) {
      *props.out = control.get();
    }
    return control;
  }

  std::unique_ptr<Spacer> spacer() { return std::make_unique<Spacer>(); }

} // namespace ui
