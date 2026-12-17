#pragma once

#include <array>
#include <span>

#include <windows.h>

#include <cfgmgr32.h>

//-----------------------------------------------------------------------------

namespace battery
{
	enum class Kind
	{
		keyboard,
		numpad,
		mouse,
		gamepad,
		other
	};

	constexpr auto	maxDevices = 16;

	// No default member values: zero-initialised globals of these stay out of the exe
	struct Device
	{
		std::array<wchar_t, MAX_DEVICE_ID_LEN>	id;
		std::array<wchar_t, 128>				name;	// tooltip length
		Kind									kind;
		int										percent;
	};

	struct Devices
	{
		std::array<Device, maxDevices>	items;
		int								count;

		[[ nodiscard ]] std::span<const Device> list () const { return { items.data (), size_t ( count ) }; }
	};

	// Posted to the window when a controller went into or came out of a charging grip rail, or one on an 8BitDo adapter
	// was switched on or off; a scan has the new state right away
	constexpr auto	changedMessage = UINT ( WM_APP + 2 );

	// window receives WM_DEVICECHANGE whenever a Bluetooth device connects or disconnects, a radio comes or goes, or a HID
	// device is plugged in or out, and changedMessage
	void watchConnections ( HWND window );

	// Feed WM_DEVICECHANGE here; true = the set of connected devices may have changed
	[[ nodiscard ]] bool onDeviceChange ( HWND window, WPARAM wParam, LPARAM lParam );

	// Connected Bluetooth input devices (keyboards, mice, gamepads) that report a battery level, the rails of a
	// Joy-Con Charging Grip and a controller on an 8BitDo adapter, sorted by name
	void scan ( Devices& devices );
}
//-----------------------------------------------------------------------------
