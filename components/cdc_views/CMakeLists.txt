# CDC Views - Reusable Standard View Components
# Contains ListView, T9Input, Slider, PinEntry, DateInput, TimeInput, etc.

# Agent debug sources (cdc_badge_agent env only)
set(agent_debug_srcs "")
if(CDC_AGENT_DEBUG)
    set(agent_debug_srcs "src/ViewDescribe.cpp")
endif()

idf_component_register(
    SRCS
        "src/ListView.cpp"
        "src/SliderView.cpp"
        "src/PinEntryView.cpp"
        "src/DateInputView.cpp"
        "src/TimeInputView.cpp"
        "src/MessageBox.cpp"
        "src/T9InputView.cpp"
        "src/TextEdit.cpp"
        "src/PasswordT9View.cpp"
        "src/InfoView.cpp"
        "src/MarkdownParser.cpp"
        "src/MarkdownView.cpp"
        "src/ImageView.cpp"
        "src/ToastView.cpp"
        "src/ContextMenuView.cpp"
        "src/QRCodeView.cpp"
        "src/QrRaster.cpp"
        "src/MonoSurface.cpp"
        "src/ConfirmView.cpp"
        "src/TouchConfirm.cpp"
        "src/TouchPrompt.cpp"
        "src/RenderHelpers.cpp"
        "src/HtmlViewerHook.cpp"
        "src/CanvasView.cpp"
        "src/CanvasAnim.cpp"
        "src/ColorPickerView.cpp"
        "src/FrameSequencer.cpp"
        "src/FrameStore.cpp"
        "src/Fonts.cpp"
        "src/Icons.cpp"
        "src/IconRender.cpp"
        "src/IconPickerView.cpp"
        "src/CountBubble.cpp"
        ${agent_debug_srcs}
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_ui
        cdc_core
        cdc_hal
        cdc_log
        CalEPD
        Adafruit-GFX
        cdc_image
)
