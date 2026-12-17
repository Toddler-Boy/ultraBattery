#include <algorithm>
#include <array>
#include <optional>

#include <windows.h>

#include <initguid.h>

#include <bluetoothapis.h>
#include <bthdef.h>
#include <cfgmgr32.h>
#include <dbt.h>
#include <devpkey.h>
#include <hidclass.h>

#include "Battery.h"
#include "Text.h"

//-----------------------------------------------------------------------------

namespace
{
	// Written by the Windows Bluetooth stack from the device's GATT Battery Service
	DEFINE_DEVPROPKEY ( batteryLevelKey, 0x104EA319, 0x6EE2, 0x4701, 0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5, 2 );

	// Undocumented, the Bluetooth stack's live link state (the battery level stays cached after a disconnect)
	DEFINE_DEVPROPKEY ( connectedKey, 0x83DA6326, 0x97A6, 0x4088, 0x94, 0x53, 0xA1, 0x92, 0x3F, 0x57, 0x3B, 0x29, 15 );

	auto	radio = HANDLE ( nullptr );
	auto	radioNotification = HDEVNOTIFY ( nullptr );

	// The present device IDs of one enumerator as a REG_MULTI_SZ style list; ids == nullptr = none
	struct IdList
	{
		wchar_t*	ids = nullptr;

		explicit IdList ( const wchar_t* enumerator )
		{
			constexpr auto	flags = ULONG ( CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT );

			for ( ;; )
			{
				auto	length = ULONG ( 0 );
				if ( CM_Get_Device_ID_List_SizeW ( &length, enumerator, flags ) != CR_SUCCESS )
					return;

				ids = static_cast<wchar_t*> ( HeapAlloc ( GetProcessHeap (), 0, length * sizeof ( wchar_t ) ) );
				if ( ids == nullptr )
					return;

				const auto	result = CM_Get_Device_ID_ListW ( enumerator, ids, length, flags );
				if ( result == CR_SUCCESS )
					return;

				release ();
				if ( result != CR_BUFFER_SMALL )
					return;
			}
		}

		~IdList () { release (); }

		IdList ( const IdList& ) = delete;
		IdList& operator= ( const IdList& ) = delete;

		void release ()
		{
			if ( ids != nullptr )
				HeapFree ( GetProcessHeap (), 0, ids );
			ids = nullptr;
		}
	};

	template <typename T>
	bool property ( DEVINST node, const DEVPROPKEY& key, DEVPROPTYPE wanted, T& value )
	{
		auto	type = DEVPROPTYPE ( 0 );
		auto	size = ULONG ( sizeof ( value ) );

		// Zeroed text buffers keep two wchar_t spare, so a full string list stays double-terminated
		if constexpr ( requires { value.data (); } )
			size -= sizeof ( wchar_t ) * 2;

		return CM_Get_DevNode_PropertyW ( node, &key, &type, reinterpret_cast<PBYTE> ( &value ), &size, 0 ) == CR_SUCCESS && type == wanted;
	}

	std::optional<int> batteryLevel ( DEVINST node )
	{
		auto	level = BYTE ( 0 );
		if ( ! property ( node, batteryLevelKey, DEVPROP_TYPE_BYTE, level ) )
			return std::nullopt;

		return int ( level );
	}

	bool isConnected ( DEVINST node )
	{
		auto	connected = DEVPROP_BOOLEAN ( DEVPROP_FALSE );
		return property ( node, connectedKey, DEVPROP_TYPE_BOOLEAN, connected ) && connected == DEVPROP_TRUE;
	}

	bool hasHardwareId ( DEVINST node, const wchar_t* wanted )
	{
		auto	ids = std::array<wchar_t, 1024> {};
		if ( ! property ( node, DEVPKEY_Device_HardwareIds, DEVPROP_TYPE_STRING_LIST, ids ) )
			return false;

		for ( const auto* id = ids.data (); *id != 0; id = text::next ( id ) )
			if ( text::equals ( id, wanted, true ) )
				return true;

		return false;
	}

	// The HID collections sit two levels down (BTHLE device, GATT HID service, HID collection)
	bool hasDescendantWithHardwareId ( DEVINST node, const wchar_t* wanted, int depth )
	{
		auto	child = DEVINST ( 0 );
		for ( auto result = CM_Get_Child ( &child, node, 0 ); result == CR_SUCCESS; result = CM_Get_Sibling ( &child, child, 0 ) )
			if ( hasHardwareId ( child, wanted ) || ( depth > 1 && hasDescendantWithHardwareId ( child, wanted, depth - 1 ) ) )
				return true;

		return false;
	}

	// Container categories are "Input.Keyboard", "Input.Mouse", "Input.Gaming" and so on; nullopt = not an input device
	std::optional<battery::Kind> categoryKind ( DEVINST node )
	{
		auto	categories = std::array<wchar_t, 256> {};
		if ( ! property ( node, DEVPKEY_DeviceContainer_Category, DEVPROP_TYPE_STRING_LIST, categories ) )
			return std::nullopt;

		for ( const auto* category = categories.data (); *category != 0; category = text::next ( category ) )
		{
			if ( text::equals ( category, L"Input.Keyboard" ) )
				return battery::Kind::keyboard;
			if ( text::equals ( category, L"Input.Mouse" ) )
				return battery::Kind::mouse;
			if ( text::equals ( category, L"Input.Gaming" ) )
				return battery::Kind::gamepad;
			if ( text::startsWith ( category, L"Input." ) )
				return battery::Kind::other;
		}

		return std::nullopt;
	}

	// Devices without a Bluetooth appearance report the category "Unknown", their HID collections identify them.
	// Keyboards often carry a mouse collection too, so the keyboard one decides first
	std::optional<battery::Kind> inputKind ( DEVINST node )
	{
		if ( hasDescendantWithHardwareId ( node, L"HID_DEVICE_SYSTEM_GAME", 2 ) )
			return battery::Kind::gamepad;

		if ( const auto kind = categoryKind ( node ) )
			return kind;

		if ( hasDescendantWithHardwareId ( node, L"HID_DEVICE_SYSTEM_KEYBOARD", 2 ) )
			return battery::Kind::keyboard;
		if ( hasDescendantWithHardwareId ( node, L"HID_DEVICE_SYSTEM_MOUSE", 2 ) )
			return battery::Kind::mouse;

		return std::nullopt;
	}

	// A numpad declares the same key range as a full keyboard, only its name tells them apart
	bool isNumpadName ( const wchar_t* name )
	{
		return std::ranges::any_of ( std::array { L"Numpad", L"Num Pad", L"Keypad" }, [ & ] ( const wchar_t* part ) { return text::contains ( name, part ); } );
	}

	bool hidInterface ( const wchar_t* id, std::array<wchar_t, 512>& path )
	{
		return CM_Get_Device_Interface_ListW ( const_cast<GUID*> ( &GUID_DEVINTERFACE_HID ), const_cast<DEVINSTID_W> ( id ), path.data (),
											   ULONG ( path.size () - 1 ), CM_GET_DEVICE_INTERFACE_LIST_PRESENT ) == CR_SUCCESS && path[ 0 ] != 0;
	}

	// A HID interface opened for a request and its reply
	struct HidDevice
	{
		HANDLE		handle = INVALID_HANDLE_VALUE;
		HANDLE		event = nullptr;
		OVERLAPPED	overlapped = {};

		explicit HidDevice ( const wchar_t* interfacePath )
		{
			handle = CreateFileW ( interfacePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr );
			if ( handle == INVALID_HANDLE_VALUE )
				return;

			event = CreateEventW ( nullptr, TRUE, FALSE, nullptr );
			overlapped.hEvent = event;
		}

		~HidDevice ()
		{
			if ( event != nullptr )
				CloseHandle ( event );
			if ( handle != INVALID_HANDLE_VALUE )
				CloseHandle ( handle );
		}

		HidDevice ( const HidDevice& ) = delete;
		HidDevice& operator= ( const HidDevice& ) = delete;

		[[ nodiscard ]] bool isOpen () const { return handle != INVALID_HANDLE_VALUE; }

		// USB wants exactly the output report length
		template <size_t length>
		bool write ( const std::array<BYTE, length>& report )
		{
			auto	transferred = DWORD ( 0 );
			return WriteFile ( handle, report.data (), DWORD ( report.size () ), nullptr, &overlapped ) != FALSE
				   || ( GetLastError () == ERROR_IO_PENDING && GetOverlappedResult ( handle, &overlapped, &transferred, TRUE ) != FALSE );
		}

		// parse ( report, length ) gives the level of a report that carries one
		template <typename Parse>
		std::optional<int> readLevel ( ULONGLONG timeout, Parse parse )
		{
			auto		level = std::optional<int> {};
			auto		report = std::array<BYTE, 512> {};
			auto		transferred = DWORD ( 0 );
			const auto	deadline = GetTickCount64 () + timeout;

			while ( ! level && GetTickCount64 () < deadline )
			{
				ResetEvent ( event );
				if ( ReadFile ( handle, report.data (), DWORD ( report.size () ), nullptr, &overlapped ) == FALSE && GetLastError () != ERROR_IO_PENDING )
					break;

				if ( WaitForSingleObject ( event, DWORD ( deadline - GetTickCount64 () ) ) != WAIT_OBJECT_0 )
				{
					CancelIo ( handle );
					GetOverlappedResult ( handle, &overlapped, &transferred, TRUE );
					break;
				}

				if ( GetOverlappedResult ( handle, &overlapped, &transferred, FALSE ) != FALSE )
					level = parse ( report, transferred );
			}

			return level;
		}
	};

	// Nintendo Switch Pro Controller protocol (8BitDo controllers in Switch mode and the Joy-Con Charging Grip use it too)
	constexpr auto	switchHardwareId = L"_VID&0002057E_PID&2009";
	constexpr auto	switchReplyTimeout = ULONGLONG ( 1000 );
	constexpr auto	switchStreamTimeout = ULONGLONG ( 100 );

	auto	switchPacketCounter = BYTE ( 0 );

	// Reply report 0x21 and standard report 0x30: byte 2 holds the level in its top three bits (0 empty .. 4 full)
	std::optional<int> switchLevel ( const std::array<BYTE, 512>& report, DWORD length )
	{
		constexpr auto	percentForLevel = std::array { 0, 5, 30, 66, 100 };

		if ( length <= 2 || ( report[ 0 ] != 0x21 && report[ 0 ] != 0x30 ) )
			return std::nullopt;

		return percentForLevel[ std::min ( report[ 2 ] >> 5, 4 ) ];
	}

	// Over Bluetooth the level only arrives inside replies, so a harmless "request device info" subcommand gets one
	std::optional<int> switchBluetoothLevel ( const wchar_t* interfacePath )
	{
		auto	device = HidDevice ( interfacePath );
		if ( ! device.isOpen () )
			return std::nullopt;

		// Output report 0x01: packet counter, neutral rumble, subcommand 0x02. Bluetooth wants 49 bytes
		const auto	info = std::array<BYTE, 49> { 0x01, BYTE ( switchPacketCounter++ & 0x0F ), 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40, 0x02 };
		if ( ! device.write ( info ) )
			return std::nullopt;

		return device.readLevel ( switchReplyTimeout, switchLevel );
	}

	// A grip rail streams standard reports on its own until the controller dozes off (freshly put in, or done charging).
	// The Pro Controller USB start-up brings it back: status, handshake, baud rate, handshake, USB only, report mode 0x30
	auto	gripPacketCounter = BYTE ( 0 );

	std::optional<int> switchUsbLevel ( const wchar_t* interfacePath )
	{
		auto	device = HidDevice ( interfacePath );
		if ( ! device.isOpen () )
			return std::nullopt;

		auto	level = device.readLevel ( switchStreamTimeout, switchLevel );

		for ( const auto command : { BYTE ( 0x01 ), BYTE ( 0x02 ), BYTE ( 0x03 ), BYTE ( 0x02 ), BYTE ( 0x04 ) } )
		{
			if ( level )
				return level;
			if ( ! device.write ( std::array<BYTE, 64> { 0x80, command } ) )
				return std::nullopt;
			level = device.readLevel ( switchStreamTimeout, switchLevel );
		}

		if ( level )
			return level;

		const auto	reportMode = std::array<BYTE, 64> { 0x01, BYTE ( gripPacketCounter++ & 0x0F ), 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40, 0x03, 0x30 };
		if ( ! device.write ( reportMode ) )
			return std::nullopt;

		return device.readLevel ( switchReplyTimeout, switchLevel );
	}

	// The controller's HID interface shares the Bluetooth device's container
	std::optional<int> switchControllerLevel ( DEVINST bluetoothNode )
	{
		auto	container = GUID {};
		if ( ! property ( bluetoothNode, DEVPKEY_Device_ContainerId, DEVPROP_TYPE_GUID, container ) )
			return std::nullopt;

		const auto	list = IdList ( L"HID" );
		if ( list.ids == nullptr )
			return std::nullopt;

		for ( const auto* id = list.ids; *id != 0; id = text::next ( id ) )
		{
			if ( ! text::contains ( id, switchHardwareId ) )
				continue;

			auto	node = DEVINST ( 0 );
			auto	nodeContainer = GUID {};
			if ( CM_Locate_DevNodeW ( &node, const_cast<DEVINSTID_W> ( id ), CM_LOCATE_DEVNODE_NORMAL ) != CR_SUCCESS
				 || ! property ( node, DEVPKEY_Device_ContainerId, DEVPROP_TYPE_GUID, nodeContainer ) || nodeContainer != container )
				continue;

			auto	path = std::array<wchar_t, 512> {};
			if ( hidInterface ( id, path ) )
				return switchBluetoothLevel ( path.data () );
		}

		return std::nullopt;
	}

	// 8BitDo Ultimate 2 Wireless on its 2.4 GHz adapter: the adapter's vendor interface relays a command block to the
	// controller. Command 0x0121 with 6 reply bytes asks for its status, the reply holds the percentage in byte 18
	constexpr auto	adapterHardwareId = L"VID_2DC8&PID_310B&MI_02";
	constexpr auto	adapterReplyTimeout = ULONGLONG ( 500 );

	std::optional<int> adapterLevel ( const wchar_t* interfacePath )
	{
		auto	device = HidDevice ( interfacePath );
		if ( ! device.isOpen () || ! device.write ( std::array<BYTE, 64> { 0x81, 0x04, 0x21, 0x01, 0x00, 0x00, 0x06 } ) )
			return std::nullopt;

		return device.readLevel ( adapterReplyTimeout, [] ( const std::array<BYTE, 512>& report, DWORD length ) -> std::optional<int>
		{
			if ( length <= 18 || report[ 0 ] != 0x02 || report[ 1 ] != 0x04 || report[ 4 ] != 0x21 || report[ 5 ] != 0x01 )
				return std::nullopt;

			return std::min ( int ( report[ 18 ] ), 100 );
		} );
	}

	// Nothing tells when a controller goes into or out of a grip rail (each its own HID interface, interface 1 the left
	// one) or when one on the adapter is switched on or off, so a thread polls these slots and posts changedMessage
	constexpr auto	gripHardwareId = L"VID_057E&PID_200E&MI_0";
	constexpr auto	slotPollMilliseconds = DWORD ( 2000 );
	constexpr auto	slotNames = std::array { L"Joy-Con Charging Grip, left", L"Joy-Con Charging Grip, right", L"8BitDo Ultimate 2 Wireless" };
	constexpr auto	adapterSlot = size_t ( 2 );

	struct Slot
	{
		std::array<wchar_t, MAX_DEVICE_ID_LEN>	id;
		int										percent;	// -1 = empty
	};

	auto	slots = std::array<Slot, slotNames.size ()> {};
	auto	slotsLock = SRWLOCK {};
	auto	slotWindow = HWND ( nullptr );

	void readSlots ( std::array<Slot, slotNames.size ()>& found )
	{
		for ( auto& slot : found )
			slot.percent = -1;

		const auto	list = IdList ( L"HID" );
		if ( list.ids == nullptr )
			return;

		for ( const auto* id = list.ids; *id != 0; id = text::next ( id ) )
		{
			const auto	isAdapter = text::contains ( id, adapterHardwareId );
			if ( ! isAdapter && ! text::contains ( id, gripHardwareId ) )
				continue;

			auto	path = std::array<wchar_t, 512> {};
			if ( ! hidInterface ( id, path ) )
				continue;

			const auto	percent = isAdapter ? adapterLevel ( path.data () ) : switchUsbLevel ( path.data () );
			if ( ! percent )
				continue;

			auto&	slot = found[ isAdapter ? adapterSlot : text::contains ( id, L"&MI_01" ) ? 0 : 1 ];
			lstrcpynW ( slot.id.data (), id, int ( slot.id.size () ) );
			slot.percent = *percent;
		}
	}

	DWORD WINAPI pollSlots ( void* )
	{
		SetThreadPriority ( GetCurrentThread (), THREAD_PRIORITY_BELOW_NORMAL );

		for ( ;; )
		{
			auto	found = std::array<Slot, slotNames.size ()> {};
			readSlots ( found );

			AcquireSRWLockExclusive ( &slotsLock );
			auto	changed = false;
			for ( auto index = size_t ( 0 ); index < found.size (); ++index )
				changed |= found[ index ].percent != slots[ index ].percent || ! text::equals ( found[ index ].id.data (), slots[ index ].id.data () );
			slots = found;
			ReleaseSRWLockExclusive ( &slotsLock );

			if ( changed )
				PostMessageW ( slotWindow, battery::changedMessage, 0, 0 );

			Sleep ( slotPollMilliseconds );
		}
	}

	void scanSlots ( battery::Devices& devices )
	{
		AcquireSRWLockShared ( &slotsLock );

		for ( auto index = size_t ( 0 ); index < slots.size () && devices.count < battery::maxDevices; ++index )
		{
			const auto&	slot = slots[ index ];
			if ( slot.percent < 0 )
				continue;

			auto&	device = devices.items[ devices.count++ ];
			device.id = slot.id;
			lstrcpynW ( device.name.data (), slotNames[ index ], int ( device.name.size () ) );
			device.kind = battery::Kind::gamepad;
			device.percent = slot.percent;
		}

		ReleaseSRWLockShared ( &slotsLock );
	}

	void unwatchRadio ()
	{
		if ( radioNotification != nullptr )
			UnregisterDeviceNotification ( radioNotification );
		if ( radio != nullptr )
			CloseHandle ( radio );

		radioNotification = nullptr;
		radio = nullptr;
	}

	// The connect/disconnect notifications are tied to an open radio handle
	void watchRadio ( HWND window )
	{
		unwatchRadio ();

		auto		params = BLUETOOTH_FIND_RADIO_PARAMS { sizeof ( BLUETOOTH_FIND_RADIO_PARAMS ) };
		const auto	find = BluetoothFindFirstRadio ( &params, &radio );
		if ( find == nullptr )
			return;

		BluetoothFindRadioClose ( find );

		auto	filter = DEV_BROADCAST_HANDLE {};
		filter.dbch_size = sizeof ( filter );
		filter.dbch_devicetype = DBT_DEVTYP_HANDLE;
		filter.dbch_handle = radio;
		radioNotification = RegisterDeviceNotificationW ( window, &filter, DEVICE_NOTIFY_WINDOW_HANDLE );
	}
}
//-----------------------------------------------------------------------------

void battery::watchConnections ( HWND window )
{
	// A radio that arrives later (USB dongle plugged in, re-enumerated after sleep) shows up as the first interface
	for ( const auto& guid : { GUID_BTHPORT_DEVICE_INTERFACE, GUID_DEVINTERFACE_HID } )
	{
		auto	filter = DEV_BROADCAST_DEVICEINTERFACE_W {};
		filter.dbcc_size = sizeof ( filter );
		filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
		filter.dbcc_classguid = guid;
		RegisterDeviceNotificationW ( window, &filter, DEVICE_NOTIFY_WINDOW_HANDLE );
	}

	watchRadio ( window );

	slotWindow = window;
	CreateThread ( nullptr, 0, pollSlots, nullptr, 0, nullptr );
}

bool battery::onDeviceChange ( HWND window, WPARAM wParam, LPARAM lParam )
{
	const auto*	header = reinterpret_cast<const DEV_BROADCAST_HDR*> ( lParam );
	if ( header == nullptr )
		return false;

	if ( header->dbch_devicetype == DBT_DEVTYP_DEVICEINTERFACE )
	{
		if ( wParam == DBT_DEVICEARRIVAL && reinterpret_cast<const DEV_BROADCAST_DEVICEINTERFACE_W*> ( header )->dbcc_classguid == GUID_BTHPORT_DEVICE_INTERFACE )
			watchRadio ( window );
		return wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE;
	}

	if ( header->dbch_devicetype != DBT_DEVTYP_HANDLE )
		return false;

	switch ( wParam )
	{
		case DBT_CUSTOMEVENT:
			return reinterpret_cast<const DEV_BROADCAST_HANDLE*> ( header )->dbch_eventguid == GUID_BLUETOOTH_HCI_EVENT;

		// Holding the handle would block disabling or removing the radio
		case DBT_DEVICEQUERYREMOVE:
		case DBT_DEVICEREMOVECOMPLETE:
			unwatchRadio ();
			return true;
	}

	return false;
}

void battery::scan ( Devices& devices )
{
	devices.count = 0;

	// BTHLE = Bluetooth Low Energy, BTHENUM = classic Bluetooth (battery via hands-free profile)
	for ( const auto* enumerator : { L"BTHLE", L"BTHENUM" } )
	{
		const auto	list = IdList ( enumerator );
		if ( list.ids == nullptr )
			continue;

		for ( const auto* id = list.ids; *id != 0 && devices.count < maxDevices; id = text::next ( id ) )
		{
			auto	node = DEVINST ( 0 );
			if ( CM_Locate_DevNodeW ( &node, const_cast<DEVINSTID_W> ( id ), CM_LOCATE_DEVNODE_NORMAL ) != CR_SUCCESS )
				continue;

			if ( ! isConnected ( node ) )
				continue;

			const auto	kind = inputKind ( node );
			if ( ! kind )
				continue;

			auto	percent = batteryLevel ( node );
			if ( ! percent && *kind == Kind::gamepad )
				percent = switchControllerLevel ( node );
			if ( ! percent )
				continue;

			auto&	device = devices.items[ devices.count++ ];
			lstrcpynW ( device.id.data (), id, int ( device.id.size () ) );
			if ( ! property ( node, DEVPKEY_Device_FriendlyName, DEVPROP_TYPE_STRING, device.name ) )
				lstrcpynW ( device.name.data (), id, int ( device.name.size () ) );

			device.kind = *kind == Kind::keyboard && isNumpadName ( device.name.data () ) ? Kind::numpad : *kind;
			device.percent = *percent;
		}
	}

	scanSlots ( devices );

	std::ranges::sort ( devices.items.data (), devices.items.data () + devices.count,
						[] ( const Device& a, const Device& b ) { return text::less ( a.name.data (), b.name.data () ); } );
}
//-----------------------------------------------------------------------------
