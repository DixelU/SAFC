#pragma once

#include <imgui.h>

#include <algorithm>
#include <cmath>

namespace safc::imgui_ui::editor_navigation
{
// Keep the child scrollbar and its ancestors from also responding to a
// wheel event handled by a timeline. Claim both axes on hover, before motion.
inline void claim_wheel()
{
	ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelX);
	ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
}

struct wheel_input
{
	double vertical = 0; // Rows, positive toward the top.
	double scroll = 0;   // Tenths of the visible duration, positive toward earlier ticks.
	double zoom = 0;
};

inline wheel_input wheel(double rows_per_step = 3.)
{
	const auto& io = ImGui::GetIO();
	wheel_input result;
	result.scroll = io.MouseWheelH;
	if (io.KeyShift)
		result.scroll += io.MouseWheel;
	else if (io.KeyCtrl)
		result.zoom = io.MouseWheel;
	else
		result.vertical = rows_per_step * io.MouseWheel;
	return result;
}

// Keep the tick under the pointer fixed when zooming. The caller bounds the
// result to the song timeline or the slice being compared.
inline void navigate_time(double& start, double& span, double fraction, wheel_input input,
	double min_span, double max_span)
{
	if (input.zoom)
	{
		const auto next = std::clamp(span / std::pow(1.25, input.zoom), min_span, max_span);
		start += (span - next) * std::clamp(fraction, 0., 1.);
		span = next;
	}
	start -= input.scroll * .1 * span;
}

inline void zoom_keys(int& low, int& high, int cursor_key, double wheel_delta)
{
	const int keys = high - low + 1;
	const double target = std::clamp(keys / std::pow(1.2, wheel_delta), 1., 128.);
	// A manually filtered one- or two-key range must still zoom back out.
	int next = int(std::lround(target));
	if (next == keys && std::abs(wheel_delta) >= 1.)
		next = std::clamp(keys + (wheel_delta < 0 ? 1 : -1), 1, 128);
	if (keys == next)
		return;
	const double fraction = double(high - cursor_key) / keys;
	high = std::clamp(cursor_key + int(next * fraction), next - 1, 127);
	low = high - next + 1;
}

inline void pan_keys(int& low, int& high, int shift)
{
	const int distance = std::clamp(shift, -low, 127 - high);
	low += distance;
	high += distance;
}
}
