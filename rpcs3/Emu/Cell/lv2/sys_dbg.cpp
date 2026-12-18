#include "stdafx.h"
#include "sys_dbg.h"
#include "sys_event.h"

#include "Emu/IdManager.h"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/Cell/PPUThread.h"

#include "Emu/Cell/ErrorCodes.h"

#include "Emu/Cell/PPUInterpreter.h"
#include "Emu/Cell/Modules/sys_lv2dbg.h"
#include "Emu/Memory/vm_locking.h"

#include "util/asm.hpp"

void ppu_register_function_at(u32 addr, u32 size, ppu_intrp_func_t ptr = nullptr);

LOG_CHANNEL(sys_dbg);

error_code sys_dbg_read_process_memory(s32 pid, u32 address, u32 size, vm::ptr<void> data)
{
	sys_dbg.warning("sys_dbg_read_process_memory(pid=0x%x, address=0x%llx, size=0x%x, data=*0x%x)", pid, address, size, data);

	// Todo(TGEnigma): Process lookup (only 1 process exists right now)
	if (pid != 1)
	{
		return CELL_LV2DBG_ERROR_DEINVALIDARGUMENTS;
	}

	if (!size || !data)
	{
		return CELL_LV2DBG_ERROR_DEINVALIDARGUMENTS;
	}

	ensure(cpu_thread::get_current())->state += cpu_flag::wait;
	vm::writer_lock lock;

	// Check if data destination is writable
	if (!vm::check_addr(data.addr(), vm::page_writable, size))
	{
		return CELL_EFAULT;
	}

	// Check if the source is readable
	if (!vm::check_addr(address, vm::page_readable, size))
	{
		return CELL_EFAULT;
	}

	std::memmove(data.get_ptr(), vm::base(address), size);

	return CELL_OK;
}

error_code sys_dbg_write_process_memory(s32 pid, u32 address, u32 size, vm::cptr<void> data)
{
	sys_dbg.warning("sys_dbg_write_process_memory(pid=0x%x, address=0x%llx, size=0x%x, data=*0x%x)", pid, address, size, data);

	// Todo(TGEnigma): Process lookup (only 1 process exists right now)
	if (pid != 1)
	{
		return CELL_LV2DBG_ERROR_DEINVALIDARGUMENTS;
	}

	if (!size || !data)
	{
		return CELL_LV2DBG_ERROR_DEINVALIDARGUMENTS;
	}

	// Check if data source is readable
	if (!vm::check_addr(data.addr(), vm::page_readable, size))
	{
		return CELL_EFAULT;
	}

	// Check destination (can be read-only actually)
	if (!vm::check_addr(address, vm::page_readable, size))
	{
		return CELL_EFAULT;
	}

	ensure(cpu_thread::get_current())->state += cpu_flag::wait;
	vm::writer_lock lock;

	// Again
	if (!vm::check_addr(data.addr(), vm::page_readable, size) || !vm::check_addr(address, vm::page_readable, size))
	{
		return CELL_EFAULT;
	}

	const u8* data_ptr = static_cast<const u8*>(data.get_ptr());

	if ((address >> 28) == 0xDu)
	{
		// Stack pages (4k pages is the exception here)
		std::memmove(vm::base(address), data_ptr, size);
		return CELL_OK;
	}

	const u32 end = address + size;

	for (u32 i = address, exec_update_size = 0; i < end;)
	{
		const u32 op_size = std::min<u32>(utils::align<u32>(i + 1, 0x10000), end) - i;

		const bool is_exec = vm::check_addr(i, vm::page_executable | vm::page_readable);

		if (is_exec)
		{
			exec_update_size += op_size;
			i += op_size;
		}

		if ((!is_exec || i >= end) && exec_update_size > 0)
		{
			// Commit executable data update
			// The read memory is also super ptr so memmove can work correctly on all implementations
			const u32 before_addr = i - exec_update_size;
			std::memmove(vm::get_super_ptr(before_addr), vm::get_super_ptr(data.addr() + (before_addr - address)), exec_update_size);
			ppu_register_function_at(before_addr, exec_update_size);
			exec_update_size = 0;

			if (i >= end)
			{
				break;
			}
		}

		if (!is_exec)
		{
			std::memmove(vm::base(i), data_ptr + (i - address), op_size);
			i += op_size;
		}
	}

	return CELL_OK;
}

// VSH joins its crash handler immediately after finalization. Until LV2 debug
// events are emulated, cancel only that handler's outstanding receive. Leave
// queue ownership, the join, and the choice of shutdown or reboot to VSH.
error_code sys_dbg_finalize_ppu_exception_handler(ppu_thread& ppu, u32 queue_id)
{
	if (!g_cfg.misc.start_xmb_on_boot || !Emu.IsVsh())
	{
		sys_dbg.todo("sys_dbg_finalize_ppu_exception_handler(queue=0x%x)", queue_id);
		return CELL_OK;
	}

	ppu.state += cpu_flag::wait;
	const auto result = idm::get<lv2_obj, lv2_event_queue>(queue_id, [notify = lv2_obj::notify_all_t()](lv2_event_queue& queue) -> u32
	{
		std::lock_guard lock(queue.mutex);
		auto* waiter = queue.pq;

		if (queue.type != SYS_PPU_QUEUE || queue.key != SYS_EVENT_QUEUE_LOCAL || !waiter || waiter->next_cpu ||
			!queue.events.empty() || (waiter->state & cpu_flag::again) || *waiter->ppu_tname.load() != "_system_crashdump_handler_")
		{
			return 0;
		}

		const u32 id = waiter->id;
		queue.unqueue(queue.pq, waiter);
		waiter->gpr[3] = CELL_ECANCELED;
		lv2_obj::awake(waiter);
		return id;
	});

	if (result && result.ret)
	{
		sys_dbg.notice("XMB: cancelled crash handler receive (thread=0x%x, queue=0x%x)", result.ret, queue_id);
	}
	else
	{
		sys_dbg.warning("XMB: no matching crash handler waiting on queue 0x%x", queue_id);
	}

	return CELL_OK;
}
