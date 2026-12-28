#pragma once

#include "platform_dialogs.h"
#include <memory>
#include <string>

namespace safc::imgui_ui
{
class diagnostics_panel
{
public:
	explicit diagnostics_panel(native_dialogs dialogs = {});
	~diagnostics_panel();
	void open_file(std::wstring path);
	void draw(bool* open);
	void shutdown();
	bool busy() const;

private:
	struct scan_job;
	native_dialogs dialogs_;
	std::unique_ptr<scan_job> job_;
	std::string error_;
	bool errors_only_ = false;
	int selected_ = 0;

	void draw_controls();
	void draw_report();
};
}
