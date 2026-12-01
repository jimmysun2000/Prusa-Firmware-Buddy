// screen_printing.cpp
#include "screen_printing.hpp"
#include "marlin_client.hpp"
#include <common/marlin_vars.hpp>
#include <marlin_stubs/skippable_gcode.hpp>
#include "print_utils.hpp"
#include <buddy/ffconf.h>
#include "ScreenHandler.hpp"
#include <ctime>
#include "../lang/format_print_will_end.hpp"
#include "utility_extensions.hpp"
#include "odometer.hpp"
#include "liveadjust_z.hpp"
#include "screen_move_z.hpp"
#include "metric.h"
#include "screen_menu_tune.hpp"
#include <guiconfig/guiconfig.h>
#include <img_resources.hpp>
#include <option/has_crash_detection.h>
#include <option/has_human_interactions.h>
#include <option/has_loadcell.h>
#include <option/has_mmu2.h>
#include <option/has_toolchanger.h>
#include <option/has_indx.h>
#include <option/has_tool_crash_recovery.h>
#include <option/has_tool_mapping.h>
#include <option/xl_enclosure_support.h>
#include <option/has_auto_retract.h>
#include <bsod/bsod.h>
#include <utils/string_builder.hpp>
#include <gui/event/knob_event.hpp>
#include <config_store/store_instance.hpp>

#if HAS_LARGE_DISPLAY()
    #include "print_layer_info.hpp"
#endif

#if HAS_MMU2()
    #include <feature/prusa/MMU2/mmu2_mk4.h>
    #include <window_msgbox.hpp>
    #include <mmu2/maintenance.hpp>
#endif

#include <feature/print_status_message/print_status_message_mgr.hpp>
#include <feature/print_status_message/print_status_message_formatter_buddy.hpp>

#include "Marlin/src/module/motion.h"

#if HAS_CRASH_DETECTION()
    #include "../Marlin/src/feature/prusa/crash_recovery.hpp"
#endif

#include <option/buddy_enable_connect.h>
#if BUDDY_ENABLE_CONNECT()
    #include <connect/connect.hpp>
    #include <connect/marlin_printer.hpp>
#endif

#if PRINTER_IS_PRUSA_XL()
    #include <gui/screen/screen_bed_mesh.hpp>
#endif

#if XL_ENCLOSURE_SUPPORT()
    #include <feature/chamber/bed_cooldown.hpp>
#endif

#if HAS_AUTO_RETRACT() && HAS_TOOLCHANGER() && PRINTER_IS_PRUSA_XL()
    #include <marlin_server.hpp>
#endif

using namespace marlin_server;

printing_state_t screen_printing_data_t::GetState() const {
    return state__readonly__use_change_print_state;
}

static bool is_waiting_for_connect_set_ready() {
#if BUDDY_ENABLE_CONNECT()
    return connect_client::is_connect_registered() && !connect_client::MarlinPrinter::is_printer_ready();
#else
    // #error dead code found by automatic analyses (see BFW-5461)
    return false;
#endif
}

/// \returns whether a skippable operation runs after the print has finished (the bed cool-down)
static bool is_skippable_after_print([[maybe_unused]] printing_state_t state) {
#if XL_ENCLOSURE_SUPPORT()
    const State print_state = marlin_vars().print_state;
    return state == printing_state_t::SKIPPABLE_OPERATION
        && (print_state == State::Finished || print_state == State::Exit)
        // Leaves the screen as it was while the bed cool-down cannot run
        && config_store().xl_enclosure_bed_heating.get();
#else
    return false;
#endif
}

/// \returns whether a skippable operation runs while the print is being stopped (the retract of the used tools)
static bool is_skippable_while_stopping([[maybe_unused]] printing_state_t state) {
#if HAS_AUTO_RETRACT() && HAS_TOOLCHANGER() && PRINTER_IS_PRUSA_XL()
    return state == printing_state_t::SKIPPABLE_OPERATION && marlin_vars().print_state == State::Aborting_UnloadFilament;
#else
    return false;
#endif
}

/// \returns whether the bed cool-down runs after the print has finished
static bool is_bed_cooldown_after_print() {
#if XL_ENCLOSURE_SUPPORT()
    const State print_state = marlin_vars().print_state;
    return buddy::bed_cooldown().is_active() && (print_state == State::Finished || print_state == State::Exit);
#else
    return false;
#endif
}

/// Skips the operation that runs after the print has finished
static void skip_after_print() {
    skippable_gcode().request_skip();
#if XL_ENCLOSURE_SUPPORT()
    buddy::bed_cooldown().request_skip();
#endif
}

void screen_printing_data_t::tuneAction() {
    if (buttons[std::to_underlying(BtnSocket::Left)].IsShadowed()) {
        return;
    }
    switch (GetState()) {
    case printing_state_t::PRINTING:
    case printing_state_t::SKIPPABLE_OPERATION:
    case printing_state_t::PAUSED:
        Screens::Access()->Open(ScreenFactory::Screen<ScreenMenuTune>);
        break;
    case printing_state_t::PRINTED:
        if (is_waiting_for_connect_set_ready()) {
#if BUDDY_ENABLE_CONNECT()
            connect_client::MarlinPrinter::set_printer_ready(true);
#endif
            set_tune_icon_and_label(); // Disable Set Ready button
        }
    default:
        break;
    }
}

void screen_printing_data_t::pauseAction() {
    if (buttons[std::to_underlying(BtnSocket::Middle)].IsShadowed()) {
        return;
    }
    switch (GetState()) {
    case printing_state_t::PRINTING:
        marlin_client::print_pause();
        change_print_state();
        break;
    case printing_state_t::SKIPPABLE_OPERATION:
        if (is_skippable_after_print(GetState())) {
            skip_after_print();
        } else {
            skippable_gcode().request_skip();
        }
        change_print_state();
        break;
    case printing_state_t::PAUSED:
        marlin_client::print_resume();
        change_print_state();
        break;
    case printing_state_t::STOPPED:
    case printing_state_t::PRINTED:
        screen_printing_reprint();
        change_print_state();
        break;
    default:
        break;
    }
}

void screen_printing_data_t::stopAction() {
    if (buttons[std::to_underlying(BtnSocket::Right)].IsShadowed()) {
        return;
    }
    switch (GetState()) {
    case printing_state_t::STOPPED:
    case printing_state_t::PRINTED:
        marlin_client::print_exit();
        return;
    case printing_state_t::PAUSING:
    case printing_state_t::RESUMING:
        return;
    case printing_state_t::SKIPPABLE_OPERATION:
        if (is_skippable_after_print(GetState())) {
            // Nothing to abort after the print, stop the operation instead
            skip_after_print();
            return;
        }
        if (is_skippable_while_stopping(GetState())) {
            // The print is already being stopped
            skippable_gcode().request_skip();
            return;
        }
        [[fallthrough]];
    default: {
        if (MsgBoxWarning(_("Are you sure to stop this printing?"), Responses_YesNo, 1)
            == Response::Yes) {
            stop_retracts_tools = false;
#if HAS_AUTO_RETRACT() && HAS_TOOLCHANGER() && PRINTER_IS_PRUSA_XL()
            // Asked only when the stop would run it; any answer but Yes stops as without it
            stop_retracts_tools = marlin_server::print_abort_may_retract_tools()
                && MsgBoxWarning(_("Retract all used tools now (the head will home over the print)?"), Responses_YesNo, 1) == Response::Yes;
#endif
            stop_pressed = true;
            waiting_for_abort = true;
            if (stop_retracts_tools) {
                marlin_client::print_abort_retracting_tools();
            } else {
                marlin_client::print_abort();
            }
            change_print_state();
        } else {
            return;
        }
    }
    }
}

/******************************************************************************/

namespace {
constexpr size_t column_left { 30 };

constexpr size_t row_0 { 104 };
constexpr size_t row_height { 20 };

constexpr size_t get_row(size_t idx) {
    return row_0 + idx * row_height;
}

#if HAS_MINI_DISPLAY()
constexpr auto etime_val_font { Font::small };
#elif HAS_LARGE_DISPLAY()
constexpr auto etime_val_font { Font::normal };

constexpr auto arrow_left_res { &img::arrow_left_10x16 };

constexpr size_t middle_of_buttons { 185 + 40 };
constexpr Rect16 arrow_left_rect { column_left - arrow_left_res->w, middle_of_buttons - arrow_left_res->h / 2, arrow_left_res->w, arrow_left_res->h };
constexpr Rect16 arrow_left_touch_rect = Rect16::AddPadding(arrow_left_rect, padding_t<int8_t> { 16, 16, 16, 16 });

constexpr size_t rotating_circles_height { 5 };
constexpr size_t rotating_circles_width { 35 };
constexpr size_t rotating_circles_left_offset { 0 };
constexpr Rect16 rotating_circles_rect { column_left + rotating_circles_left_offset, get_row(1) + height(etime_val_font) + 5, rotating_circles_width, rotating_circles_height };

// Info field label, value and the rotating circles below them
constexpr Rect16 info_field_rect { column_left, get_row(0), 200, static_cast<uint16_t>(rotating_circles_rect.Top() + rotating_circles_height - get_row(0)) };
constexpr Rect16 info_field_touch_rect = Rect16::AddPadding(info_field_rect, padding_t<int8_t> { 8, 4, 8, 8 });

constexpr Rect16 end_result_body_rect { 0, row_0 - EndResultBody::extra_top_space, GuiDefaults::ScreenWidth, GuiDefaults::ScreenHeight - GuiDefaults::FooterHeight - row_0 };
#endif

} // namespace

screen_printing_data_t::screen_printing_data_t()
    : ScreenPrintingModel(_(caption))
#if (HAS_LARGE_DISPLAY())
    , print_progress(this)
    , arrow_left(this, arrow_left_rect, arrow_left_res)
    , rotating_circles(this, rotating_circles_rect, std::to_underlying(CurrentlyShowing::_count))
#endif
#if HAS_MINI_DISPLAY()
    , w_filename(this, Rect16(10, 33, 220, 29))
    , w_progress(this, Rect16(10, 70, GuiDefaults::RectScreen.Width() - 2 * 10, 16))
    , w_progress_txt(this, Rect16(10, 86, GuiDefaults::RectScreen.Width() - 2 * 10, 30)) // font: Normal (11x18 px)
    , w_time_label(this, Rect16(10, 128, 101, 20), is_multiline::no)
    , w_time_value(this, Rect16(10, 148, 101, 20), is_multiline::no)
    , w_etime_label(this, Rect16(130, 128, 101, 20), is_multiline::no)
    , w_etime_value(this, Rect16(120, 148, 111, 37), is_multiline::yes)
#elif HAS_LARGE_DISPLAY()
    , w_filename(this, Rect16(30, 38, 420, 24))
    , w_progress(this, Rect16(30, 65, GuiDefaults::RectScreen.Width() - 2 * 30, 16))
    , w_progress_txt(this, EndResultBody::get_progress_txt_rect(row_0)) // Left side option: 30, 115, 100, 54 | font: Large (53x30 px)
    , w_etime_label(this, Rect16(30, get_row(0), 150, 20), is_multiline::no) // Right side option: 300, 118, 150, 20
    , w_etime_value(this, Rect16(30, get_row(1), 200, 23), is_multiline::no) // Right side option: 250, 138, 200, 23
#endif // USE_<display>
    , message_timer(0)
    , stop_pressed(false)
    , waiting_for_abort(false)
    , stop_retracts_tools(false)
    , state__readonly__use_change_print_state(printing_state_t::INITIAL)
#if HAS_MINI_DISPLAY()
    , time_end_format(PT_t::init)
    , message_popup(this, Rect16::Merge(std::array<Rect16, 4>({ w_time_label.GetRect(), w_time_value.GetRect(), w_etime_label.GetRect(), w_etime_value.GetRect() })), is_multiline::yes)
#elif HAS_LARGE_DISPLAY()
    , end_result_body(this, end_result_body_rect) // safe to pass even if order changes because EndScreen constructor doesn't use it (therefore guaranteed to be valid)
    , message_popup(this, Rect16(30, get_row(0), 250, 70), is_multiline::yes) // Rect for printing messages from marlin.
#endif // USE_<display>
{
    // we will handle HELD_RELEASED event in this window
    DisableLongHoldScreenAction();

    // Hide popup, only show it when we have a message to show
    message_popup.set_visible(false);
    message_popup.SetAlignment(Align_t::LeftTop());
    message_popup.SetPadding({ 0, 2, 0, 2 });

    strlcpy(text_filament.data(), "999m", text_filament.size());

#if HAS_MINI_DISPLAY()
    // ST7789 specific adjustments
    Align_t align = Align_t::RightBottom();
    w_filename.SetAlignment(Align_t::LeftBottom());
    w_progress_txt.SetAlignment(Align_t::Center());
    w_etime_label.SetAlignment(Align_t::RightBottom());
    w_etime_value.SetAlignment(Align_t::RightTop());
    w_etime_value.SetPadding({ 0, 5, 0, 2 });

    w_progress_txt.set_font(EndResultBody::progress_font);

    // ST7789 specific variable and it's label
    w_time_label.set_font(Font::small);
    w_time_label.SetAlignment(align);
    w_time_label.SetPadding({ 0, 2, 0, 2 });
    w_time_label.SetText(_(EndResultBody::txt_printing_time));

    w_time_value.set_font(Font::small);
    w_time_value.SetAlignment(align);
    w_time_value.SetPadding({ 0, 2, 0, 2 });
#elif HAS_LARGE_DISPLAY()
    // ILI_9488 specific adjustments
    w_filename.SetAlignment(Align_t::LeftTop());
    w_progress_txt.SetAlignment(EndResultBody::progress_alignment);
    w_etime_label.SetAlignment(Align_t::LeftBottom());
    w_etime_value.SetAlignment(Align_t::LeftBottom());
    w_etime_value.SetPadding({ 0, 2, 0, 2 });

    w_etime_label.SetTextColor(COLOR_SILVER);
    w_progress_txt.set_font(EndResultBody::progress_font);
#endif // USE_<display>

    strlcpy(text_filename.data(), GCodeInfo::getInstance().GetGcodeFilename(), text_filename.size());
    w_filename.set_font(Font::big);
    w_filename.SetPadding({ 0, 0, 0, 0 });
    w_filename.SetText(string_view_utf8::MakeRAM(text_filename.data()));

    w_etime_label.set_font(Font::small);

#if HAS_LARGE_DISPLAY()
    print_progress.init_gcode_info();

    if (const uint8_t pinned = config_store().print_screen_info_field.get(); pinned > 0 && pinned <= std::to_underlying(CurrentlyShowing::_count)) {
        pinned_item = static_cast<CurrentlyShowing>(pinned - 1);
    }
#endif

    // Execute first print time update loop
    updateTimes();

    w_etime_value.set_font(etime_val_font);

#if HAS_LARGE_DISPLAY()
    print_progress.Pause();
    last_e_axis_position = marlin_vars().logical_curr_pos[MARLIN_VAR_INDEX_E];

    rotating_circles.set_one_circle_mode(true);

    hide_end_result_fields();
    arrow_left.Hide();
#endif
}

void screen_printing_data_t::windowEvent(window_t *sender, GUI_event_t event, void *param) {
    /// check stop clicked when MBL is running
    const printing_state_t p_state = GetState();

    switch (event) {

    case GUI_event_t::LOOP: {
#if PRINTER_IS_PRUSA_XL()
        bed_mesh_popup_after_probing(p_state == printing_state_t::PRINTING);
#endif

        if (
            stop_pressed
            && waiting_for_abort
            && marlin_vars().gcode_command.get() != Cmd::G29
            && (p_state == printing_state_t::ABORTING || p_state == printing_state_t::PAUSED)) {
            if (stop_retracts_tools) {
                marlin_client::print_abort_retracting_tools();
            } else {
                marlin_client::print_abort();
            }
            waiting_for_abort = false;
            break;
        }

        change_print_state();

        /// -- Print time update loop
        updateTimes();

        /// -- close screen when print is done / stopped and USB media is removed
        if (!marlin_vars().media_inserted && (p_state == printing_state_t::PRINTED || p_state == printing_state_t::STOPPED)) {
            marlin_client::print_exit();
            break;
        }

#if HAS_LARGE_DISPLAY()
        if (p_state == printing_state_t::PRINTING) {
            const auto &vars = marlin_vars();
            const bool midprint = vars.logical_curr_pos[MARLIN_VAR_INDEX_Z] >= 1.0f;
            const bool extruder_moved = (vars.logical_curr_pos[MARLIN_VAR_INDEX_E] - last_e_axis_position) > 0
                && vars.logical_curr_pos[MARLIN_VAR_INDEX_E] > 0
                && last_e_axis_position > 0; // Ignore negative movements and reset of E position (e.g. retraction)
            if (print_progress.isPaused() && midprint && extruder_moved) {
                print_progress.Resume();
            } else if (print_progress.isPaused()) {
                last_e_axis_position = vars.logical_curr_pos[MARLIN_VAR_INDEX_E];
            }

        } else if (p_state == printing_state_t::PRINTED && !shown_end_result) {
            start_showing_end_result();
        }
#endif

// Update status message
#if HAS_LARGE_DISPLAY()
        if (!print_progress.IsVisible())
#endif
        {
            const auto new_msg = print_status_message().current_message();
            if (new_msg.message != current_message) {
                decltype(message_text) new_text;
                StringBuilder sb(new_text);
                PrintStatusMessageFormatterBuddy::format(sb, new_msg.message);
                if (strcmp(message_text.data(), new_text.data())) {
                    strlcpy(message_text.data(), new_text.data(), message_text.size());
                    message_popup.SetText(string_view_utf8::MakeRAM(message_text.data()));
                    message_popup.Invalidate();
                }

                current_message = new_msg.message;
                message_popup.set_visible(bool(new_msg));
            }
        }

        const bool stoppedOrPrinted = (p_state == printing_state_t::STOPPED) || (p_state == printing_state_t::PRINTED);
        set_remaining_time_visible(!message_popup.IsVisible() && !stoppedOrPrinted);
#if HAS_MINI_DISPLAY()
        // Hide time information when popup is visible [BFW-6677]
        set_print_time_visible(!message_popup.IsVisible() && !stoppedOrPrinted);
#elif HAS_LARGE_DISPLAY()
        rotating_circles.set_visible(!stoppedOrPrinted);
        [&] {
            if (is_skippable_after_print(p_state)) {
                // Keep the progress screen out of the way of the status message
                print_progress.Pause();
                return;
            }
            switch (p_state) {
            case printing_state_t::PRINTED:
                print_progress.Pause();
                return;
            case printing_state_t::STOPPED:
                print_progress.StoppedMode();
                return;
            case printing_state_t::PRINTING:
            case printing_state_t::PAUSED:
            case printing_state_t::PAUSING:
            case printing_state_t::RESUMING:
            case printing_state_t::REHEATING:
            case printing_state_t::ABORTING:
            case printing_state_t::SKIPPABLE_OPERATION:
            case printing_state_t::INITIAL:
                print_progress.PrintingMode();
                return;
            }
            bsod_unreachable();
        }();
#endif
        break;
    }

    case GUI_event_t::MEDIA: {
        /// -- check for enable/disable resume button
        set_pause_icon_and_label();

        break;
    }

    case GUI_event_t::HELD_RELEASED:
        if (marlin_vars().logical_curr_pos[2 /* Z Axis */] <= 1.0f && p_state == printing_state_t::PRINTING) {
            open_live_adjust_z_screen();
        } else if (p_state == printing_state_t::PRINTED || p_state == printing_state_t::STOPPED) {
            open_move_z_screen();
        }
        break;

#if HAS_LARGE_DISPLAY()
    case GUI_event_t::KNOB: {
        auto &ctx = *static_cast<GuiEventContext *>(param);
        auto &ev = ctx.event.value<gui_event::KnobEvent>();

        const bool leftmost_button_focused = (buttons[0].IsEnabled() && buttons[0].IsFocused()) || (!buttons[0].IsEnabled() && buttons[1].IsFocused());
        if (ev.diff < 0 && leftmost_button_focused) {
            if (shown_end_result) {
                start_showing_end_result();
                ctx.accept();
            } else if (w_etime_value.HasVisibleFlag()) {
                advance_info_field();
                ctx.accept();
                return; // Accepted, the focus chain must not process it
            }
        }
        break;
    }
#endif

#if HAS_TOUCH()
    case GUI_event_t::TOUCH_SWIPE_LEFT:
    case GUI_event_t::TOUCH_SWIPE_RIGHT:
        // Touch swipe left/right toggles showing end result
        if (showing_end_result) {
            stop_showing_end_result();
        } else {
            start_showing_end_result();
        }
        break;

    case GUI_event_t::TOUCH_CLICK: {
        const auto point = event_conversion_union { .pvoid = param }.point;
        // Clicking on the left arrow also shows end result
        if (!showing_end_result && arrow_left_touch_rect.Contain(point)) {
            start_showing_end_result();
        } else if (!showing_end_result && w_etime_value.HasVisibleFlag() && info_field_touch_rect.Contain(point)) {
            advance_info_field();
        }
        break;
    }
#endif

#if HAS_LARGE_DISPLAY()
    case GUI_event_t::CHILD_CHANGED:
        if (showing_end_result) {
            stop_showing_end_result();
        }
        break;
#endif

    default:
        break;
    }

#if HAS_LARGE_DISPLAY()
    if (!showing_end_result) {
        ScreenPrintingModel::windowEvent(sender, event, param);
    }
#else
    ScreenPrintingModel::windowEvent(sender, event, param);
#endif
}

#if HAS_LARGE_DISPLAY()
void screen_printing_data_t::start_showing_end_result() {

    // hide previous
    for (auto &button : buttons) {
        button.Hide();
    }

    for (auto &label : labels) {
        label.Hide();
    }

    arrow_left.Hide();
    w_progress_txt.Hide();

    set_remaining_time_visible(false); // OK because currently we never show remaining time at the end

    // show end result

    end_result_body.Show();
    CaptureNormalWindow(end_result_body);

    showing_end_result = true;
    shown_end_result = true;
}

void screen_printing_data_t::stop_showing_end_result() {
    // show previous
    for (auto &button : buttons) {
        button.Show();
    }

    for (auto &label : labels) {
        label.Show();
    }

    w_progress_txt.Show();

    hide_end_result_fields();

    arrow_left.Show();

    showing_end_result = false;
}

void screen_printing_data_t::hide_end_result_fields() {
    end_result_body.Hide();
    ReleaseCaptureOfNormalWindow();
}
#endif

void screen_printing_data_t::set_remaining_time_visible(bool visible) {
    w_etime_label.set_visible(visible);
    w_etime_value.set_visible(visible);
    updateTimes(); // make sure the data is valid
}

#if HAS_MINI_DISPLAY()
void screen_printing_data_t::set_print_time_visible(bool visible) {
    w_time_label.set_visible(visible);
    w_time_value.set_visible(visible);
    updateTimes(); // make sure the data is valid
}
#endif

#if HAS_LARGE_DISPLAY()
bool screen_printing_data_t::update_validities() {
    auto time_to_end = marlin_vars().time_to_end.get();
    auto time_to_change = marlin_vars().time_to_pause.get();

    bool changed = false;

    auto update_validity = [&](CurrentlyShowing item, bool new_validity) {
        if (currently_showing_valid[item].first != new_validity) {
            currently_showing_valid[item].first = new_validity;
            changed = true;
        }
    };

    bool new_end_time_valid = (time_to_end != marlin_server::TIME_TO_END_INVALID) && (time_to_end <= 60 * 60 * 24 * 365);
    bool new_remaining_time_valid = new_end_time_valid;
    bool new_time_to_change_valid = (time_to_change != marlin_server::TIME_TO_END_INVALID);

    update_validity(CurrentlyShowing::end_time, new_end_time_valid);
    update_validity(CurrentlyShowing::remaining_time, new_remaining_time_valid);
    update_validity(CurrentlyShowing::time_to_change, new_time_to_change_valid);
    update_validity(CurrentlyShowing::layer, print_layer_info().has_value());

    return changed;
}

size_t screen_printing_data_t::reindex_rotating_circles() {
    size_t cnt = 0;
    for (size_t i = 0; i < std::to_underlying(CurrentlyShowing::_count); ++i) {
        if (currently_showing_valid[i].first) {
            currently_showing_valid[i].second = cnt++;
        }
    }
    return cnt;
}

void screen_printing_data_t::advance_info_field() {
    // A pinned item that is invalid is not shown, so the cycle restarts from the first item
    const bool showing_pinned = (pinned_item == currently_showing);
    std::optional<CurrentlyShowing> next;
    for (size_t i = showing_pinned ? std::to_underlying(currently_showing) + 1 : 0; i < std::to_underlying(CurrentlyShowing::_count); ++i) {
        if (currently_showing_valid[i].first) {
            next = static_cast<CurrentlyShowing>(i);
            break;
        }
    }

    pinned_item = next;
    config_store().print_screen_info_field.set(static_cast<uint8_t>(next ? std::to_underlying(*next) + 1 : 0));

    if (next) {
        currently_showing = *next;
        rotating_circles.set_index(currently_showing_valid[currently_showing].second);
    }
    rotating_circles.set_on_color(next ? COLOR_ORANGE : COLOR_WHITE);
    last_update_time_s = ticks_s(); // Rotation (if back to it) continues after a full period
    updateTimes();
}

#endif

void screen_printing_data_t::updateTimes() {
#if HAS_MINI_DISPLAY()
    PT_t time_format = print_time.update_loop(time_end_format, &w_etime_value, &w_time_value);

    if (time_format != time_end_format) {
        switch (time_format) {
        case PT_t::init: // should not happen
            return;
        case PT_t::countdown:
            w_etime_label.SetText(_(PrintTime::EN_STR_COUNTDOWN));
            break;
        case PT_t::timestamp:
            w_etime_label.SetText(_(PrintTime::EN_STR_TIMESTAMP));
            break;
        }

        time_end_format = time_format;
    }
#elif HAS_LARGE_DISPLAY()

    if (!w_etime_value.HasVisibleFlag() || !w_etime_label.HasVisibleFlag()) {
        return;
    }

    if (auto now = ticks_s(); now - last_update_time_s > rotation_time_s) {
        // do rotation

        // Some validity changed, update the indexing of fields
        if (update_validities()) {
            valid_count = reindex_rotating_circles();
            rotating_circles.set_max_circles(valid_count);
        }

        if (valid_count == 0) { // Should never happen since we never invalidate print time, just to make sure
            this->Hide();
            return;
        } else if (!this->IsVisible()) {
            this->Show();
        }

        if (pinned_item && currently_showing_valid[*pinned_item].first) {
            this->currently_showing = *pinned_item;
        } else {
            // find next valid item
            auto curr = this->currently_showing;
            do {
                curr = static_cast<CurrentlyShowing>(
                    (std::to_underlying(curr) + 1) % std::to_underlying(CurrentlyShowing::_count));
            } while (!currently_showing_valid[curr].first);

            this->currently_showing = curr;
        }

        rotating_circles.set_index(currently_showing_valid[currently_showing].second);
        rotating_circles.set_on_color(pinned_item == currently_showing ? COLOR_ORANGE : COLOR_WHITE);

        last_update_time_s = now;
    }

    auto time_to_end = marlin_vars().time_to_end.get();
    auto time_to_change = marlin_vars().time_to_pause.get();
    bool layer_exact = false;

    switch (currently_showing) {

    case CurrentlyShowing::end_time:
        w_etime_label.SetText(_(PrintTime::EN_STR_TIMESTAMP));
        PrintTime::print_end_time(time_to_end, w_etime_value_buffer);
        break;

    case CurrentlyShowing::remaining_time:
        w_etime_label.SetText(_(PrintTime::EN_STR_COUNTDOWN));
        PrintTime::print_formatted_duration(time_to_end, w_etime_value_buffer);
        break;

    case CurrentlyShowing::time_since_start:
        w_etime_label.SetText(_(EndResultBody::txt_printing_time));
        PrintTime::print_formatted_duration(marlin_vars().print_duration.get(), w_etime_value_buffer, true);
        break;

    case CurrentlyShowing::time_to_change:
        w_etime_label.SetText(_("Next change in"));
        PrintTime::print_formatted_duration(time_to_change, w_etime_value_buffer);
        break;

    case CurrentlyShowing::layer:
        w_etime_label.SetText(_("Layer"));
        if (const auto layers = print_layer_info()) {
            snprintf(w_etime_value_buffer.data(), w_etime_value_buffer.size(), "%u/%u", static_cast<unsigned>(layers->current), static_cast<unsigned>(layers->total));
            layer_exact = layers->exact;
        } else {
            // Validity is refreshed only on rotation; the marker alone reads as unknown
            w_etime_value_buffer[0] = '\0';
        }
        break;

    case CurrentlyShowing::_count:
        debug_assert(false); // invalid value, should never happen
        break;
    }

    // Add unknown marker
    // (time since start is always exact, not influenced by the print speed; the layer is exact only when the G-code reports it)
    if ((currently_showing == CurrentlyShowing::layer && !layer_exact)
        || (marlin_vars().print_speed != 100 && currently_showing != CurrentlyShowing::time_since_start && currently_showing != CurrentlyShowing::layer)) {
        strlcat(w_etime_value_buffer.data(), "?", w_etime_value_buffer.size());
    }

    w_etime_value.SetText(string_view_utf8::MakeRAM(w_etime_value_buffer.data()));
    w_etime_value.SetTextColor(GuiDefaults::COLOR_VALUE_VALID);

    w_etime_value.Invalidate(); // just to make sure

#endif
}

void screen_printing_data_t::screen_printing_reprint() {
    marlin_client::print_start(GCodeInfo::getInstance().GetGcodeFilepath(), marlin_client::PreviewSkipIfAble::preview, marlin_client::ResetToolMapping::no);
    screen_printing_data_t::updateTimes(); // reinit, but should be already set correctly
    SetButtonIconAndLabel(BtnSocket::Middle, BtnRes::Stop, LabelRes::Stop);
    header.SetText(_(caption));
}

void screen_printing_data_t::set_pause_icon_and_label() {
    switch (GetState()) {
    case printing_state_t::INITIAL:
    case printing_state_t::PRINTING:
        EnableButton(BtnSocket::Middle);
        SetButtonIconAndLabel(BtnSocket::Middle, BtnRes::Pause, LabelRes::Pause);
        break;
    case printing_state_t::SKIPPABLE_OPERATION:
        EnableButton(BtnSocket::Middle);
        SetButtonIconAndLabel(BtnSocket::Middle, BtnRes::Resume, LabelRes::Skip);
        break;
    case printing_state_t::PAUSING:
        DisableButton(BtnSocket::Middle);
        SetButtonIconAndLabel(BtnSocket::Middle, BtnRes::Pause, LabelRes::Pausing);
        break;
    case printing_state_t::PAUSED:
        EnableButton(BtnSocket::Middle);
        SetButtonIconAndLabel(BtnSocket::Middle, BtnRes::Resume, LabelRes::Resume);
        if (!marlin_vars().media_inserted) {
            DisableButton(BtnSocket::Middle);
        }
        break;
    case printing_state_t::RESUMING:
        DisableButton(BtnSocket::Middle);
        SetButtonIconAndLabel(BtnSocket::Middle, BtnRes::Resume, LabelRes::Resuming);
        break;
    case printing_state_t::REHEATING:
        DisableButton(BtnSocket::Middle);
        SetButtonIconAndLabel(BtnSocket::Middle, BtnRes::Resume, LabelRes::Reheating);
        break;
    case printing_state_t::STOPPED:
    case printing_state_t::PRINTED:
        EnableButton(BtnSocket::Middle);
        SetButtonIconAndLabel(BtnSocket::Middle, BtnRes::Reprint, LabelRes::Reprint);
        break;
    case printing_state_t::ABORTING:
        DisableButton(BtnSocket::Middle);
        break;
    }

    switch (GetState()) {
    case printing_state_t::PAUSING:
        header.SetText(_("PAUSING ..."));
        break;
    case printing_state_t::PAUSED:
        header.SetText(_("PAUSED"));
        break;
    case printing_state_t::ABORTING:
        header.SetText(_("ABORTING ..."));
        break;
    case printing_state_t::STOPPED:
        header.SetText(_("STOPPED"));
        break;
    case printing_state_t::PRINTED:
        header.SetText(_("FINISHED"));
        break;
    case printing_state_t::SKIPPABLE_OPERATION:
        if (is_skippable_after_print(GetState())) {
            header.SetText(_("FINISHED"));
        } else if (is_skippable_while_stopping(GetState())) {
            header.SetText(_("ABORTING ..."));
        } else {
            header.SetText(_(caption));
        }
        break;
    default: // else printing
        header.SetText(_(caption));
        break;
    }
}

void screen_printing_data_t::set_tune_icon_and_label() {
    SetButtonIconAndLabel(BtnSocket::Left, BtnRes::Settings, LabelRes::Settings);

    switch (GetState()) {
    case printing_state_t::SKIPPABLE_OPERATION:
        if (is_skippable_after_print(GetState()) || is_skippable_while_stopping(GetState())) {
            // Nothing to tune after the print or while it is being stopped
            DisableButton(BtnSocket::Left);
            break;
        }
        [[fallthrough]];
    case printing_state_t::PRINTING:
    case printing_state_t::PAUSED:
        EnableButton(BtnSocket::Left);
        break;
    case printing_state_t::ABORTING:
        DisableButton(BtnSocket::Left);
        break;
    case printing_state_t::PRINTED:
        if (is_waiting_for_connect_set_ready()) {
            EnableButton(BtnSocket::Left);
            SetButtonIconAndLabel(BtnSocket::Left, BtnRes::SetReady, LabelRes::SetReady);
        } else {
            DisableButton(BtnSocket::Left);
        }
        break;
    default:
        DisableButton(BtnSocket::Left);
        break;
    }
}

void screen_printing_data_t::set_stop_icon_and_label() {
    switch (GetState()) {
    case printing_state_t::STOPPED:
    case printing_state_t::PRINTED:
        EnableButton(BtnSocket::Right);
        SetButtonIconAndLabel(BtnSocket::Right, BtnRes::Home, LabelRes::Home);
        break;
    case printing_state_t::PAUSING:
    case printing_state_t::RESUMING:
        DisableButton(BtnSocket::Right);
        SetButtonIconAndLabel(BtnSocket::Right, BtnRes::Stop, LabelRes::Stop);
        break;
    case printing_state_t::REHEATING:
        EnableButton(BtnSocket::Right);
        SetButtonIconAndLabel(BtnSocket::Right, BtnRes::Stop, LabelRes::Stop);
        break;
    case printing_state_t::ABORTING:
        DisableButton(BtnSocket::Right);
        break;
    default:
        EnableButton(BtnSocket::Right);
        SetButtonIconAndLabel(BtnSocket::Right, BtnRes::Stop, LabelRes::Stop);
        break;
    }
}

void screen_printing_data_t::change_print_state() {
    printing_state_t st = [&] {
        switch (marlin_vars().print_state) {
        case State::Idle:
        case State::PrintPreviewInit:
        case State::PrintPreviewImage:
        case State::PrintPreviewConfirmed:
        case State::PrintPreviewQuestions:
#if HAS_TOOL_MAPPING()
        case State::PrintPreviewToolsMapping:
#endif
        case State::PrintInit:
            return printing_state_t::INITIAL;
        case State::Printing:
            return printing_state_t::PRINTING;
        case State::PowerPanic_AwaitingResume:
        case State::MediaErrorRecovery_BufferData:
        case State::Paused:
            // stop_pressed = false;
            return printing_state_t::PAUSED;
        case State::Pausing_Begin:
        case State::Pausing_WaitIdle:
        case State::Pausing_ParkHead:
// When print is paused, progress screen needs to reinit it's thumbnail file handler
// because USB removal error crashes file handler access. Progress screen should not be enabled during pause -> reinit on EVERY pause
#if HAS_LARGE_DISPLAY()
            print_progress.Pause();
#endif
            return printing_state_t::PAUSING;
        case State::Resuming_Reheating:
            stop_pressed = false;
            return printing_state_t::REHEATING;
        case State::Resuming_BufferData:
        case State::Resuming_Begin:
        case State::Resuming_ExecutingGCodeInterrupt:
        case State::Resuming_UnparkHead_XY:
        case State::Resuming_UnparkHead_ZE:
        case State::CrashRecovery_Begin:
        case State::CrashRecovery_Retracting:
        case State::CrashRecovery_Lifting:
        case State::CrashRecovery_ToolchangePowerPanic:
#if HAS_INDX()
        case State::PowerPanic_FinishIndxToolchange:
#endif
        case State::CrashRecovery_XY_Measure:
#if HAS_TOOL_CRASH_RECOVERY()
        case State::CrashRecovery_Tool_Pickup:
#endif
        case State::CrashRecovery_XY_HOME:
        case State::CrashRecovery_HOMEFAIL:
        case State::CrashRecovery_Axis_NOK:
        case State::CrashRecovery_Repeated_Crash:
        case State::PowerPanic_Resume:
            stop_pressed = false;
#if HAS_LARGE_DISPLAY()
            print_progress.Resume();
#endif
            return printing_state_t::RESUMING;
        case State::Aborting_Begin:
        case State::Aborting_WaitIdle:
        case State::Aborting_UnloadFilament:
        case State::Aborting_ParkHead:
        case State::Aborting_Preview:
            stop_pressed = false;
            return printing_state_t::ABORTING;
        case State::Finishing_WaitIdle:
        case State::Finishing_UnloadFilament:
        case State::Finishing_ParkHead:
            return printing_state_t::PRINTING;
        case State::Aborted:
            stop_pressed = false;
            return printing_state_t::STOPPED;
        case State::Finished:
        case State::Exit:
            stop_pressed = false;
            return printing_state_t::PRINTED;
        case State::PowerPanic_acFault:
        case State::SerialPrintInit:
            // It is questionable in this case if it is really printing at this
            // point. But at least in case of power panic, it _can_ happen. It
            // won't show on the screen, but we don't want to BSOD.
            //
            // In that case, the display is turned off, but the GUI thread
            // still runs (even though it doesn't show anywhere).
            return printing_state_t::PRINTING;
        }
        bsod_unreachable();
    }();
    if (stop_pressed) {
        st = printing_state_t::ABORTING;
    }
    if (skippable_gcode().is_running() || is_bed_cooldown_after_print()) {
        st = printing_state_t::SKIPPABLE_OPERATION;
    }
    if (state__readonly__use_change_print_state != st) {
        state__readonly__use_change_print_state = st;
        set_pause_icon_and_label();
        set_tune_icon_and_label();
        set_stop_icon_and_label();
    }
    if (st == printing_state_t::PRINTED || st == printing_state_t::STOPPED || st == printing_state_t::PAUSED) {
        Odometer_s::instance().force_to_eeprom();
#if HAS_TOOLCHANGER() && !HAS_INDX()
        Odometer_s::instance().force_tool_stats_to_eeprom();
#endif
    }
}
