#include "stdafx.h"
#include "Emu/CPU/CPUThread.h"
#include "Emu/IdManager.h"
#include "Emu/System.h"
#include "Emu/emu_callbacks.h"
#include "Emu/system_config.h"
#include "Emu/VFS.h"

#include "Emu/Cell/ErrorCodes.h"
#include "sys_event.h"
#include "sys_fs.h"
#include "util/shared_ptr.hpp"

#include "sys_storage.h"
#include "xmb_bdvd.h"
#include "xmb_core_probe.h"
#include "xmb_disc_trace.h"

#include <cstdlib>
#include <mutex>
#include <optional>
#include <string_view>

LOG_CHANNEL(sys_storage);

extern u32 ppu_get_exported_func_addr(u32 fnid, const std::string& module_name);

namespace
{
	struct storage_manager
	{
		// This is probably wrong and should be assigned per fd or something
		atomic_ptr<lv2_event_queue> asyncequeue;

		// Serialize both command paths through delivery of the poll response.
		std::mutex xmb_mutex;
		xmb_bdvd::media_state xmb_media;
		xmb_bdvd::trace_session trace;
		xmb_bdvd::disc_watch watch;
		xmb_bdvd::drive_probe probe;
		xmb_bdvd::service_read service_read;
		shared_ptr<lv2_storage> trace_drive;
		shared_ptr<lv2_event_queue> trace_queue;
		u32 context_word = 0;
		bool learning = false;
		u32 listener_id = 0;
		shared_ptr<lv2_event_queue> listener;
	};

	// Called under xmb_mutex. Only record validity, never a guest RAM dump.
	std::optional<u32> drive_word(u32 address)
	{
		be_t<u32> value{};
		if (address < 0x10000 || (address & 3) || !vm::try_access(address, &value, sizeof(value), false))
		{
			return {};
		}
		return static_cast<u32>(value);
	}

	void trace_service_slot(const storage_manager& manager, const char* stage)
	{
		if (manager.trace.enabled)
		{
			const auto& probe = manager.probe;
			const auto word = drive_word(probe.slot());
			sys_storage.notice("XMB: BD service (%s) slot=0x%x shared=%d readable=%d populated=%d",
				stage, probe.slot(), probe.service && probe.service == probe.bd_service, word.has_value(), word.value_or(0) != 0);
		}
	}

	// Only a validated manual insert can signal the interpreter session.
	// Never signal at startup, on a poll, during eject or on LLVM.
	void trace_manual_insert(storage_manager& manager)
	{
		const auto* mode = std::getenv("VIRTUALPS3_XMB_PASSIVE");
		const bool passive = mode && std::string_view(mode) == "1";
		if (!manager.trace.can_notify(passive) || g_cfg.core.ppu_decoder != ppu_decoder_type::_static)
		{
			sys_storage.notice("XMB: polling only (trace=%d, polled=%d, sent=%d, passive=%d)",
				manager.trace.enabled, manager.trace.polled, manager.trace.sent, passive);
			return;
		}

		const u32 id = manager.listener_id;
		const auto q = id ? idm::get_unlocked<lv2_obj, lv2_event_queue>(id) : shared_ptr<lv2_event_queue>{};
		if (!q || q.get() != manager.listener.get() || q->type != SYS_PPU_QUEUE)
		{
			sys_storage.warning("XMB: missing or stale trace listener, polling only");
			return;
		}

		// Use the medium listener registered by VSH. Its separate BDVD IPC
		// queue handles internal messages and is not a second target.
		// A waiting PPU can resume before send returns.
		manager.watch.active = xmb_bdvd::requested_mode() == xmb_bdvd::trace_mode::service;
		if (const auto error = q->send(0, 3, xmb_bdvd::insertion_data, BDVD_DRIVE))
		{
			manager.watch.active = false;
			sys_storage.warning("XMB: trace listener busy or closed (error=0x%x)", +error);
			return;
		}

		manager.trace.sent = true;
		manager.probe.armed = xmb_bdvd::binds_drive(xmb_bdvd::requested_mode()) && manager.probe.polled;
		sys_storage.notice("XMB: sent one manual BD event (queue=0x%x, profile=0x%x)", id, xmb_bdvd::ps3_bd_profile);
	}

	void trace_xmb_core(const char* stage)
	{
		const u32 getter = ppu_get_exported_func_addr(0x16fa740a, "x3"); // xCore_GetInterface
		const u32 storage = ppu_get_exported_func_addr(0xcb1d791d, "x3"); // StorageDriverAccess
		const auto sample = xmb_bdvd::inspect_core(getter, storage, [](u32 address, u32& value)
		{
			be_t<u32> data{};
			if (!vm::try_access(address, &data, sizeof(data), false))
			{
				return false;
			}
			value = data;
			return true;
		});

		sys_storage.notice("XMB: xCore snapshot (%s): %s (getter=%d, storage=%d, steps=%u, opcode=%u, loads=%u)",
			stage, sample.status, getter != 0, storage != 0, sample.steps, sample.opcode, sample.loads);
	}

	bool has_xmb_drive()
	{
		return g_cfg.misc.start_xmb_on_boot && Emu.IsVsh();
	}

	shared_ptr<lv2_storage> get_xmb_drive(u32 fd)
	{
		if (has_xmb_drive())
		{
			if (auto handle = idm::get_unlocked<lv2_storage>(fd); handle && handle->device_id == BDVD_DRIVE)
			{
				return handle;
			}
		}

		return {};
	}

	u32 current_worker()
	{
		const auto* cpu = cpu_thread::get_current();
		return cpu ? cpu->id : 0;
	}

	// Revalidate guest words and object identities even when IDs are recycled.
	bool live_drive(const storage_manager& manager, u32 source)
	{
		const auto& probe = manager.probe;
		if (!manager.trace.sent || !manager.xmb_media.present || !Emu.IsRunning() ||
			g_cfg.core.ppu_decoder != ppu_decoder_type::_static || drive_word(source) != 0u)
		{
			return false;
		}

		const auto drive = get_xmb_drive(probe.fd);
		const auto queue = drive ? idm::get_unlocked<lv2_obj, lv2_event_queue>(drive->xmb_queue_id.load()) : shared_ptr<lv2_event_queue>{};
		return drive && drive.get() == manager.trace_drive.get() && queue && queue.get() == manager.trace_queue.get() &&
			queue->type == SYS_PPU_QUEUE && drive_word(probe.fd_slot) == probe.fd && drive_word(probe.context) == manager.context_word;
	}

	// Learn only from a successful async request, after completion delivery.
	// Merely opening the drive or seeing a pointer on a different job is insufficient.
	void observe_reply(storage_manager& manager, u32 fd, u64 cmd, const xmb_bdvd::reply& reply,
		const shared_ptr<lv2_storage>& drive, const shared_ptr<lv2_event_queue>& queue)
	{
		auto& probe = manager.probe;
		if (!manager.trace.enabled || probe.fd != fd || manager.trace_drive.get() != drive.get())
		{
			return;
		}
		if (manager.service_read.worker && manager.trace_queue.get() == queue.get() &&
			manager.service_read.complete(current_worker(), reply.disc_info, reply.size))
		{
			sys_storage.notice("XMB: disc-info delivered, watching this worker's BD slot reads");
		}
		if (cmd == xmb_bdvd::get_profile && manager.learning)
		{
			manager.learning = false;
			trace_service_slot(manager, "profile");
			auto* sample = xmb_bdvd::active_sample;
			if (sample)
			{
				sample->finished = true;
			}
			const auto word = drive_word(sample ? sample->context : 0);
			if (sample && sample->remaining && sample->saw_fd && sample->fd_slot == probe.fd_slot &&
				word && drive_word(probe.fd_slot) == fd && reply.bytes[2] == 0xff && reply.bytes[3] == xmb_bdvd::ps3_bd)
			{
				probe.driver = sample->driver;
				probe.context = sample->context;
				manager.context_word = *word;
				manager.trace_queue = queue;
			}
			sys_storage.notice("XMB: BD profile job=%d context=0x%x recent=%d fd_load=0x%x verified=%d",
				sample != nullptr, sample ? sample->context : 0, sample && sample->remaining, sample ? sample->fd_load_pc : 0, probe.context != 0);
		}
		if (reply.media_poll && reply.size == 8 && !manager.trace.polled)
		{
			manager.learning = false;
			probe.polled = probe.context && manager.trace_queue.get() == queue.get() && reply.bytes[5] == 2;
			trace_service_slot(manager, "first poll");
			sys_storage.notice("XMB: BD poll on verified drive=%d", probe.polled);
		}
	}

	// An empty result leaves unknown commands to the upstream stub.
	std::optional<error_code> xmb_identify_disc(const storage_manager& manager, xmb_bdvd::reply& reply, u64 cmd, vm::ptr<void> in, u64 inlen, vm::ptr<void> out, u64 outlen)
	{
		const auto& media = manager.xmb_media;
		std::array<u8, 10> cdb{};
		if (cmd == xmb_bdvd::atapi)
		{
			if (inlen < cdb.size())
			{
				return CELL_EINVAL;
			}
			if (!in || !vm::try_access(in.addr(), cdb.data(), sizeof(cdb), false))
			{
				return CELL_EFAULT;
			}
		}

		const char* mode = std::getenv("VIRTUALPS3_XMB_PASSIVE");
		const bool passive = mode && std::string_view(mode) == "1";
		if (cmd == xmb_bdvd::atapi && cdb[0] == xmb_bdvd::set_cd_speed && manager.watch.active && !passive && media.present)
		{
			// Preserve ten-byte transfers for other commands. Validate the
			// complete speed packet, even if VSH provided an output buffer.
			std::array<u8, xmb_bdvd::speed_packet_size> packet{};
			if (inlen < packet.size())
			{
				return CELL_EINVAL;
			}
			if (!vm::try_access(in.addr(), packet.data(), sizeof(packet), false))
			{
				return CELL_EFAULT;
			}
			const auto hint = xmb_bdvd::speed_hint(cmd, packet);
			if (!hint)
			{
				return CELL_EINVAL;
			}
			sys_storage.notice("XMB: SET CD SPEED read hint=0x%x (no data)", *hint);
			return CELL_OK;
		}
		reply = media.prepare(cmd, cdb, passive);
		if (!media.present && cmd == xmb_bdvd::atapi && cdb[0] == 0x51)
		{
			return CELL_ENXIO;
		}
		if (!reply.size)
		{
			sys_storage.warning("XMB: unhandled BD command 0x%llx (opcode=0x%x, inlen=0x%llx, outlen=0x%llx), using existing fallback",
				cmd, cdb[0], inlen, outlen);
			return std::nullopt;
		}

		if (outlen < reply.size)
		{
			return CELL_EINVAL;
		}
		if (!out || !vm::try_access(out.addr(), reply.bytes.data(), reply.size, true))
		{
			return CELL_EFAULT;
		}

		if (cmd == xmb_bdvd::get_profile)
		{
			sys_storage.notice("XMB: GET PROFILE returned 0x%x", (u32{reply.bytes[2]} << 8) | reply.bytes[3]);
		}
		else if (reply.media_poll && passive)
		{
			sys_storage.notice("XMB: passive mode, suppressing BD media change");
		}
		else if (!reply.media_poll)
		{
			sys_storage.notice("XMB: BD command 0x%llx (opcode=0x%x, bytes=%u)", cmd, cdb[0], reply.size);
		}
		return CELL_OK;
	}

	void complete_xmb_reply(storage_manager& manager, const xmb_bdvd::reply& reply)
	{
		if (reply.media_poll)
		{
			manager.xmb_media.complete(reply);
			if (!manager.trace.polled && reply.size == 8)
			{
				manager.trace.polled = true;
				trace_xmb_core("first poll");
			}
			sys_storage.notice("XMB: BD media poll completed (bytes=%u, event=0x%x, status=0x%x)", reply.size, reply.bytes[4], reply.bytes[5]);
		}
	}
}

void xmb_bdvd::observe_service(bool bd, u32 base)
{
	auto& manager = g_fxo->get<storage_manager>();
	std::lock_guard lock(manager.xmb_mutex);
	manager.service_read = {};
	(bd ? manager.probe.bd_service : manager.probe.service) = base;
	trace_service_slot(manager, bd ? "BD polling entry" : "polling entry");
}

xmb_bdvd::disc_watch* xmb_bdvd::active_watch()
{
	if (!has_xmb_drive())
	{
		return nullptr;
	}
	auto& watch = g_fxo->get<storage_manager>().watch;
	return watch.active.load() ? &watch : nullptr;
}

u32 xmb_bdvd::profile_slot()
{
	auto& manager = g_fxo->get<storage_manager>();
	std::lock_guard lock(manager.xmb_mutex);
	return manager.learning ? manager.probe.fd_slot : 0;
}

u32 xmb_bdvd::bind_disc_info(u32 driver, u32 source)
{
	auto& manager = g_fxo->get<storage_manager>();
	std::lock_guard lock(manager.xmb_mutex);
	auto& probe = manager.probe;
	trace_service_slot(manager, "read disc info");
	const auto mode = requested_mode();
	const bool live = live_drive(manager, source);
	const bool match = probe.matches(driver, source);
	probe.armed = false;
	if (!match || !live || !binds_drive(mode))
	{
		sys_storage.notice("XMB: BD argument unchanged (match=%d, live=%d, source=0x%x)", match, live, source);
		return 0;
	}
	if (mode == trace_mode::service && probe.context == probe.fd_slot)
	{
		manager.service_read = {.worker = current_worker()};
	}
	sys_storage.notice("XMB: passing verified drive context to one READ DISC INFORMATION request");
	return probe.context;
}

u32 xmb_bdvd::reload_drive(u32 driver, u32 source)
{
	auto& manager = g_fxo->get<storage_manager>();
	std::lock_guard lock(manager.xmb_mutex);
	if (requested_mode() != trace_mode::service || !manager.service_read.allows(current_worker(), manager.probe, driver, source))
	{
		return 0;
	}
	if (!live_drive(manager, source))
	{
		manager.service_read = {};
		return 0;
	}
	return manager.probe.context;
}

static void update_xmb_disc_menu(bool loaded)
{
	g_emu_callbacks.enable_disc_eject(loaded);
	g_emu_callbacks.enable_disc_insert(!loaded);
}

void xmb_bdvd::start_session()
{
	auto& manager = g_fxo->get<storage_manager>();
	std::lock_guard lock(manager.xmb_mutex);
	const auto mode = g_cfg.core.ppu_decoder == ppu_decoder_type::_static ? requested_mode() : trace_mode::off;
	manager.trace = {.enabled = mode != trace_mode::off};
	manager.watch.reset();
	manager.probe = {};
	manager.service_read = {};
	manager.trace_drive.reset();
	manager.trace_queue.reset();
	manager.learning = false;
	manager.listener_id = 0;
	manager.listener.reset();
	const bool loaded = !vfs::get("/dev_bdvd").empty();
	manager.xmb_media = {.pending = loaded, .present = loaded, .full_profile = full_profile(mode)};
	update_xmb_disc_menu(loaded);
	sys_storage.notice("XMB: manual BD controls enabled (disc present=%d)", loaded);
}

bool xmb_bdvd::insert(std::string_view root, std::string_view game)
{
	auto& manager = g_fxo->get<storage_manager>();
	std::lock_guard lock(manager.xmb_mutex);
	if (!has_xmb_drive() || !Emu.IsRunning() || manager.xmb_media.present || !mount_paths(root, game))
	{
		return false;
	}

	manager.xmb_media.set_present(true);
	update_xmb_disc_menu(true);
	trace_xmb_core("insert");
	trace_service_slot(manager, "insert");
	trace_manual_insert(manager);
	return true;
}

bool xmb_bdvd::eject()
{
	auto& manager = g_fxo->get<storage_manager>();
	std::lock_guard lock(manager.xmb_mutex);
	if (!has_xmb_drive() || !Emu.IsRunning() || !manager.xmb_media.present)
	{
		return false;
	}

	// Removing the VFS root also detaches PS3_GAME. Never delete host data.
	if (!unmount_paths())
	{
		return false;
	}

	manager.watch.active = false;
	manager.xmb_media.set_present(false);
	manager.probe.armed = false;
	manager.service_read = {};
	trace_service_slot(manager, "eject");
	trace_xmb_core("eject");
	update_xmb_disc_menu(false);
	sys_storage.notice("XMB: ejected PS3 disc, waiting for drive poll");
	return true;
}

error_code sys_storage_open(u64 device, u64 mode, vm::ptr<u32> fd, u64 flags)
{
	sys_storage.todo("sys_storage_open(device=0x%x, mode=0x%x, fd=*0x%x, flags=0x%x)", device, mode, fd, flags);

	if (device == 0)
	{
		return CELL_ENOENT;
	}

	if (!fd)
	{
		return CELL_EFAULT;
	}

	[[maybe_unused]] u64 storage_id = device & 0xFFFFF00FFFFFFFF;
	fs::file file;

	if (const u32 id = idm::make<lv2_storage>(device, std::move(file), mode, flags))
	{
		*fd = id;
		if (device == BDVD_DRIVE && has_xmb_drive() && xmb_bdvd::trace_requested())
		{
			auto& manager = g_fxo->get<storage_manager>();
			std::lock_guard lock(manager.xmb_mutex);
			auto& probe = manager.probe;
			probe = {.service = probe.service, .bd_service = probe.bd_service, .fd_slot = fd.addr(), .fd = id};
			manager.service_read = {};
			manager.trace_drive = get_xmb_drive(id);
			manager.trace_queue.reset();
			manager.learning = manager.trace.enabled && !manager.trace.polled && xmb_bdvd::binds_drive(xmb_bdvd::requested_mode());
			trace_service_slot(manager, "open");
		}
		return CELL_OK;
	}

	return CELL_EAGAIN;
}

error_code sys_storage_close(u32 fd)
{
	sys_storage.todo("sys_storage_close(fd=0x%x)", fd);

	idm::remove<lv2_storage>(fd);
	if (has_xmb_drive() && xmb_bdvd::trace_requested())
	{
		auto& manager = g_fxo->get<storage_manager>();
		std::lock_guard lock(manager.xmb_mutex);
		if (manager.probe.fd == fd)
		{
			manager.probe.armed = false;
			manager.service_read = {};
			manager.learning = false;
			manager.trace_drive.reset();
			manager.trace_queue.reset();
		}
	}

	return CELL_OK;
}

error_code sys_storage_read(u32 fd, u32 mode, u32 start_sector, u32 num_sectors, vm::ptr<void> bounce_buf, vm::ptr<u32> sectors_read, u64 flags)
{
	sys_storage.todo("sys_storage_read(fd=0x%x, mode=0x%x, start_sector=0x%x, num_sectors=0x%x, bounce_buf=*0x%x, sectors_read=*0x%x, flags=0x%x)", fd, mode, start_sector, num_sectors, bounce_buf, sectors_read, flags);

	if (!bounce_buf || !sectors_read)
	{
		return CELL_EFAULT;
	}

	std::memset(bounce_buf.get_ptr(), 0, num_sectors * 0x200ull);
	const auto handle = idm::get_unlocked<lv2_storage>(fd);

	if (!handle)
	{
		return CELL_ESRCH;
	}

	if (handle->file)
	{
		handle->file.seek(start_sector * 0x200ull);
		const u64 size = num_sectors * 0x200ull;
		const u64 result = lv2_file::op_read(handle->file, bounce_buf, size);
		num_sectors = ::narrow<u32>(result / 0x200ull);
	}

	*sectors_read = num_sectors;

	return CELL_OK;
}

error_code sys_storage_write(u32 fd, u32 mode, u32 start_sector, u32 num_sectors, vm::ptr<void> data, vm::ptr<u32> sectors_wrote, u64 flags)
{
	sys_storage.todo("sys_storage_write(fd=0x%x, mode=0x%x, start_sector=0x%x, num_sectors=0x%x, data=*=0x%x, sectors_wrote=*0x%x, flags=0x%llx)", fd, mode, start_sector, num_sectors, data, sectors_wrote, flags);

	if (!sectors_wrote)
	{
		return CELL_EFAULT;
	}

	const auto handle = idm::get_unlocked<lv2_storage>(fd);

	if (!handle)
	{
		return CELL_ESRCH;
	}

	*sectors_wrote = num_sectors;

	return CELL_OK;
}

error_code sys_storage_send_device_command(u32 dev_handle, u64 cmd, vm::ptr<void> in, u64 inlen, vm::ptr<void> out, u64 outlen)
{
	if (get_xmb_drive(dev_handle))
	{
		auto& manager = g_fxo->get<storage_manager>();
		std::lock_guard lock(manager.xmb_mutex);
		xmb_bdvd::reply reply;
		if (const auto result = xmb_identify_disc(manager, reply, cmd, in, inlen, out, outlen))
		{
			if (!*result)
			{
				complete_xmb_reply(manager, reply);
			}
			return *result;
		}
	}

	sys_storage.todo("sys_storage_send_device_command(dev_handle=0x%x, cmd=0x%llx, in=*0x%x, inlen=0x%x, out=*0x%x, outlen=0x%x)", dev_handle, cmd, in, inlen, out, outlen);

	return CELL_OK;
}

error_code sys_storage_async_configure(u32 fd, u32 io_buf, u32 equeue_id, u32 unk)
{
	sys_storage.todo("sys_storage_async_configure(fd=0x%x, io_buf=0x%x, equeue_id=0x%x, unk=*0x%x)", fd, io_buf, equeue_id, unk);

	auto& manager = g_fxo->get<storage_manager>();

	if (auto queue = idm::get_unlocked<lv2_obj, lv2_event_queue>(equeue_id))
	{
		if (auto drive = get_xmb_drive(fd))
		{
			if (queue->type != SYS_PPU_QUEUE)
			{
				return CELL_EINVAL;
			}

			std::lock_guard lock(manager.xmb_mutex);
			if (manager.probe.fd == fd && manager.trace_queue.get() != queue.get())
			{
				manager.service_read = {};
			}
			drive->xmb_queue_id = equeue_id;
			return CELL_OK;
		}

		manager.asyncequeue.store(queue);
	}
	else
	{
		return CELL_ESRCH;
	}

	return CELL_OK;
}

error_code sys_storage_async_send_device_command(u32 dev_handle, u64 cmd, vm::ptr<void> in, u64 inlen, vm::ptr<void> out, u64 outlen, u64 unk)
{
	if (auto drive = get_xmb_drive(dev_handle))
	{
		auto& manager = g_fxo->get<storage_manager>();
		std::lock_guard lock(manager.xmb_mutex);
		const auto q = idm::get_unlocked<lv2_obj, lv2_event_queue>(drive->xmb_queue_id.load());
		if (!q || q->type != SYS_PPU_QUEUE)
		{
			return CELL_ESRCH;
		}

		xmb_bdvd::reply reply;
		const auto status = xmb_identify_disc(manager, reply, cmd, in, inlen, out, outlen);
		if (status && *status)
		{
			return *status;
		}

		// The caller's tag belongs in data1. A successful command has zero
		// status. Keep the old stub completion for unimplemented commands.
		if (const auto result = q->send(0, unk, status ? 0 : unk, status ? 0 : unk))
		{
			return result;
		}
		if (status && manager.trace.enabled)
		{
			observe_reply(manager, dev_handle, cmd, reply, drive, q);
		}
		complete_xmb_reply(manager, reply);
		return CELL_OK;
	}

	sys_storage.todo("sys_storage_async_send_device_command(dev_handle=0x%x, cmd=0x%llx, in=*0x%x, inlen=0x%x, out=*0x%x, outlen=0x%x, unk=0x%x)", dev_handle, cmd, in, inlen, out, outlen, unk);

	auto& manager = g_fxo->get<storage_manager>();

	if (auto q = manager.asyncequeue.load())
	{
		q->send(0, unk, unk, unk);
	}

	return CELL_OK;
}

error_code sys_storage_async_read()
{
	sys_storage.todo("sys_storage_async_read()");

	return CELL_OK;
}

error_code sys_storage_async_write()
{
	sys_storage.todo("sys_storage_async_write()");

	return CELL_OK;
}

error_code sys_storage_async_cancel()
{
	sys_storage.todo("sys_storage_async_cancel()");

	return CELL_OK;
}

error_code sys_storage_get_device_info(u64 device, vm::ptr<StorageDeviceInfo> buffer)
{
	sys_storage.todo("sys_storage_get_device_info(device=0x%x, buffer=*0x%x)", device, buffer);

	if (!buffer)
	{
		return CELL_EFAULT;
	}

	memset(buffer.get_ptr(), 0, sizeof(StorageDeviceInfo));

	u64 storage = device & 0xFFFFF00FFFFFFFF;
	u32 dev_num = (device >> 32) & 0xFF;

	if (storage == ATA_HDD) // dev_hdd?
	{
		if (dev_num > 2)
		{
			return not_an_error(-5);
		}

		std::string u = "unnamed";
		memcpy(buffer->name, u.c_str(), u.size());
		buffer->sector_size = 0x200;
		buffer->one = 1;
		buffer->flags[1] = 1;
		buffer->flags[2] = 1;
		buffer->flags[7] = 1;

		// set partition size based on dev_num
		// stole these sizes from kernel dump, unknown if they are 100% correct
		// vsh reports only 2 partitions even though there is 3 sizes
		switch (dev_num)
		{
		case 0:
			buffer->sector_count = 0x2542EAB0; // possibly total size
			break;
		case 1:
			buffer->sector_count = 0x24FAEA98; // which makes this hdd0
			break;
		case 2:
			buffer->sector_count = 0x3FFFF8; // and this one hdd1
			break;
		}
	}
	else if (storage == BDVD_DRIVE) //	dev_bdvd?
	{
		if (dev_num > 0)
		{
			return not_an_error(-5);
		}

		std::string u = "unnamed";
		memcpy(buffer->name, u.c_str(), u.size());
		buffer->sector_count = 0x4D955;
		buffer->sector_size = 0x800;
		buffer->one = 1;
		buffer->flags[1] = 0;
		buffer->flags[2] = 1;
		buffer->flags[7] = 1;
	}
	else if (storage == USB_MASS_STORAGE_1(0))
	{
		if (dev_num > 0)
		{
			return not_an_error(-5);
		}

		std::string u = "unnamed";
		memcpy(buffer->name, u.c_str(), u.size());
		/*buffer->sector_count = 0x4D955;*/
		buffer->sector_size = 0x200;
		buffer->one = 1;
		buffer->flags[1] = 0;
		buffer->flags[2] = 1;
		buffer->flags[7] = 1;
	}
	else if (storage == NAND_FLASH)
	{
		if (dev_num > 6)
		{
			return not_an_error(-5);
		}

		std::string u = "unnamed";
		memcpy(buffer->name, u.c_str(), u.size());
		buffer->sector_size = 0x200;
		buffer->one = 1;
		buffer->flags[1] = 1;
		buffer->flags[2] = 1;
		buffer->flags[7] = 1;

		// see ata_hdd for explanation
		switch (dev_num)
		{
		case 0: buffer->sector_count = 0x80000;
			break;
		case 1: buffer->sector_count = 0x75F8;
			break;
		case 2: buffer->sector_count = 0x63E00;
			break;
		case 3: buffer->sector_count = 0x8000;
			break;
		case 4: buffer->sector_count = 0x400;
			break;
		case 5: buffer->sector_count = 0x2000;
			break;
		case 6: buffer->sector_count = 0x200;
			break;
		}
	}
	else if (storage == NOR_FLASH)
	{
		if (dev_num > 3)
		{
			return not_an_error(-5);
		}

		std::string u = "unnamed";
		memcpy(buffer->name, u.c_str(), u.size());
		buffer->sector_size = 0x200;
		buffer->one = 1;
		buffer->flags[1] = 0;
		buffer->flags[2] = 1;
		buffer->flags[7] = 1;

		// see ata_hdd for explanation
		switch (dev_num)
		{
		case 0: buffer->sector_count = 0x8000;
			break;
		case 1: buffer->sector_count = 0x77F8;
			break;
		case 2: buffer->sector_count = 0x100; // offset, 0x20000
			break;
		case 3: buffer->sector_count = 0x400;
			break;
		}
	}
	else if (storage == NAND_UNK)
	{
		if (dev_num > 1)
		{
			return not_an_error(-5);
		}

		std::string u = "unnamed";
		memcpy(buffer->name, u.c_str(), u.size());
		buffer->sector_size = 0x800;
		buffer->one = 1;
		buffer->flags[1] = 0;
		buffer->flags[2] = 1;
		buffer->flags[7] = 1;

		// see ata_hdd for explanation
		switch (dev_num)
		{
		case 0: buffer->sector_count = 0x7FFFFFFF;
			break;
		}
	}
	else
	{
		sys_storage.error("sys_storage_get_device_info(device=0x%x, buffer=*0x%x)", device, buffer);
	}

	return CELL_OK;
}

error_code sys_storage_get_device_config(vm::ptr<u32> storages, vm::ptr<u32> devices)
{
	sys_storage.todo("sys_storage_get_device_config(storages=*0x%x, devices=*0x%x)", storages, devices);

	if (storages) *storages = 6; else return CELL_EFAULT;
	if (devices)  *devices = 17; else return CELL_EFAULT;

	return CELL_OK;
}

error_code sys_storage_report_devices(u32 storages, u32 start, u32 devices, vm::ptr<u64> device_ids)
{
	sys_storage.todo("sys_storage_report_devices(storages=0x%x, start=0x%x, devices=0x%x, device_ids=0x%x)", storages, start, devices, device_ids);

	if (!device_ids)
	{
		return CELL_EFAULT;
	}

	static constexpr std::array<u64, 0x11> all_devs = []
	{
		std::array<u64, 0x11> all_devs{};
		all_devs[0] = 0x10300000000000A;

		for (int i = 0; i < 7; ++i)
		{
			all_devs[i + 1] = 0x100000000000001 | (static_cast<u64>(i) << 32);
		}

		for (int i = 0; i < 3; ++i)
		{
			all_devs[i + 8] = 0x101000000000007 | (static_cast<u64>(i) << 32);
		}

		all_devs[11] = 0x101000000000006;

		for (int i = 0; i < 4; ++i)
		{
			all_devs[i + 12] = 0x100000000000004 | (static_cast<u64>(i) << 32);
		}

		all_devs[16] = 0x100000000000003;
		return all_devs;
	}();

	if (!devices || start >= all_devs.size() || devices > all_devs.size() - start)
	{
		return CELL_EINVAL;
	}

	std::copy_n(all_devs.begin() + start, devices, device_ids.get_ptr());

	return CELL_OK;
}

error_code sys_storage_configure_medium_event(u32 fd, u32 equeue_id, u32 c)
{
	// Keep the medium listener separate from async command completions.
	if (fd == 0 && has_xmb_drive())
	{
		shared_ptr<lv2_event_queue> q;
		if (equeue_id)
		{
			q = idm::get_unlocked<lv2_obj, lv2_event_queue>(equeue_id);
			if (!q || q->type != SYS_PPU_QUEUE)
			{
				return CELL_EINVAL;
			}
			trace_xmb_core("listener");
		}

		auto& manager = g_fxo->get<storage_manager>();
		std::lock_guard lock(manager.xmb_mutex);
		if (manager.trace.enabled)
		{
			if (manager.listener.get() != q.get())
			{
				manager.service_read = {};
			}
			manager.listener_id = equeue_id;
			manager.listener = std::move(q);
		}
		sys_storage.notice("XMB: BD listener configured (queue=0x%x, trace=%d)", equeue_id, manager.trace.enabled);
		return CELL_OK;
	}

	sys_storage.todo("sys_storage_configure_medium_event(fd=0x%x, equeue_id=0x%x, c=0x%x)", fd, equeue_id, c);

	return CELL_OK;
}

error_code sys_storage_set_medium_polling_interval()
{
	sys_storage.todo("sys_storage_set_medium_polling_interval()");

	return CELL_OK;
}

error_code sys_storage_create_region()
{
	sys_storage.todo("sys_storage_create_region()");

	return CELL_OK;
}

error_code sys_storage_delete_region()
{
	sys_storage.todo("sys_storage_delete_region()");

	return CELL_OK;
}

error_code sys_storage_execute_device_command(u32 fd, u64 cmd, vm::ptr<char> cmdbuf, u64 cmdbuf_size, vm::ptr<char> databuf, u64 databuf_size, vm::ptr<u32> driver_status)
{
	sys_storage.todo("sys_storage_execute_device_command(fd=0x%x, cmd=0x%llx, cmdbuf=*0x%x, cmdbuf_size=0x%llx, databuf=*0x%x, databuf_size=0x%llx, driver_status=*0x%x)", fd, cmd, cmdbuf, cmdbuf_size, databuf, databuf_size, driver_status);

	// cmd == 2 is get device info,
	// databuf, first byte 0 == status ok?
	// byte 1, if < 0 , not ata device
	return CELL_OK;
}

error_code sys_storage_check_region_acl()
{
	sys_storage.todo("sys_storage_check_region_acl()");

	return CELL_OK;
}

error_code sys_storage_set_region_acl()
{
	sys_storage.todo("sys_storage_set_region_acl()");

	return CELL_OK;
}

error_code sys_storage_get_region_offset()
{
	sys_storage.todo("sys_storage_get_region_offset()");

	return CELL_OK;
}

error_code sys_storage_set_emulated_speed()
{
	sys_storage.todo("sys_storage_set_emulated_speed()");

	// todo: only debug kernel has this
	return CELL_ENOSYS;
}
