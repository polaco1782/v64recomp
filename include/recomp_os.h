#ifndef RECOMP_OS_H
#define RECOMP_OS_H

#include "recomp.h"

#ifdef __cplusplus
extern "C" {
#endif

// OS initialization
void recomp_os_initialize(Runtime *, MipsContext *);
void recomp_os_initialize_pi_timing(Runtime *, MipsContext *, RecompFunction init_pi_timing);
void recomp_os_get_mem_size(Runtime *, MipsContext *);

// Interrupts, threads, queues and events
void recomp_os_disable_int(Runtime *, MipsContext *);
void recomp_os_restore_int(Runtime *, MipsContext *);
void recomp_os_set_int_mask_at(Runtime *, MipsContext *, uint32_t global_address);
void recomp_os_create_thread(Runtime *, MipsContext *);
void recomp_os_start_thread(Runtime *, MipsContext *);
void recomp_os_stop_thread(Runtime *, MipsContext *);
void recomp_os_destroy_thread(Runtime *, MipsContext *);
void recomp_os_yield_thread(Runtime *, MipsContext *);
void recomp_os_get_thread_pri(Runtime *, MipsContext *);
void recomp_os_get_thread_id(Runtime *, MipsContext *);
void recomp_os_set_thread_pri(Runtime *, MipsContext *);
void recomp_os_create_mesg_queue(Runtime *, MipsContext *);
void recomp_os_send_mesg(Runtime *, MipsContext *);
void recomp_os_release_access(Runtime *, MipsContext *, uint32_t queue);
void recomp_os_create_access_queue(Runtime *, MipsContext *, uint32_t initialized, uint32_t queue, uint32_t messages);
void recomp_os_get_access(Runtime *, MipsContext *, uint32_t initialized, uint32_t queue, RecompFunction create);
void recomp_os_get_access_inline(Runtime *, MipsContext *, uint32_t initialized, uint32_t queue, uint32_t messages);
void recomp_os_jam_mesg(Runtime *, MipsContext *);
void recomp_os_recv_mesg(Runtime *, MipsContext *);
void recomp_os_set_event_mesg(Runtime *, MipsContext *);

// Address translation, caches and memory operations
void recomp_os_virtual_to_physical(Runtime *, MipsContext *);
void recomp_os_map_tlb(Runtime *, MipsContext *);
void recomp_os_unmap_tlb(Runtime *, MipsContext *);
void recomp_os_unmap_tlb_all(Runtime *, MipsContext *);
void recomp_os_writeback_dcache_all(Runtime *, MipsContext *);
void recomp_os_cache_range(Runtime *, MipsContext *);
void recomp_os_memcpy(Runtime *, MipsContext *);
void recomp_os_bcopy(Runtime *, MipsContext *);
void recomp_os_memset(Runtime *, MipsContext *);
void recomp_os_bzero(Runtime *, MipsContext *);
void recomp_os_bcmp(Runtime *, MipsContext *);
void recomp_os_strlen(Runtime *, MipsContext *);
void recomp_os_strchr(Runtime *, MipsContext *);

// Clock and timers
void recomp_os_get_count(Runtime *, MipsContext *);
void recomp_os_get_time(Runtime *, MipsContext *);
void recomp_os_set_time(Runtime *, MipsContext *);
void recomp_os_set_timer(Runtime *, MipsContext *);
void recomp_os_stop_timer(Runtime *, MipsContext *);

// Audio interface
void recomp_os_ai_get_length(Runtime *, MipsContext *);
void recomp_os_ai_device_busy(Runtime *, MipsContext *);
void recomp_os_ai_get_status(Runtime *, MipsContext *);
void recomp_os_ai_set_next_buffer(Runtime *, MipsContext *);
void recomp_os_ai_set_frequency(Runtime *, MipsContext *);

// Video interface
void recomp_os_vi_get_current_line(Runtime *, MipsContext *);
void recomp_os_vi_get_current_field(Runtime *, MipsContext *);
void recomp_os_vi_init(Runtime *, MipsContext *, uint32_t contexts, uint32_t current_global, uint32_t pal,
                       uint32_t mpal, uint32_t ntsc, uint32_t tv_global, RecompFunction swap);
void recomp_os_vi_init_clock(Runtime *, MipsContext *, uint32_t contexts, uint32_t current_global, uint32_t pal,
                             uint32_t mpal, uint32_t ntsc, uint32_t clock_global, uint32_t tv_global,
                             RecompFunction swap);
void recomp_os_vi_init_ntsc_flag(Runtime *, MipsContext *, uint32_t contexts, uint32_t current_global, uint32_t pal,
                                 uint32_t ntsc, uint32_t ntsc_flag, uint32_t clock_global, RecompFunction swap);
void recomp_os_vi_swap_context(Runtime *, MipsContext *, uint32_t);
void recomp_os_vi_swap_context_offset(Runtime *, MipsContext *, uint32_t, uint32_t);
void recomp_os_vi_swap_context_gcc(Runtime *, MipsContext *, uint32_t);
void recomp_os_vi_swap_context_offset_gcc(Runtime *, MipsContext *, uint32_t, uint32_t);
void recomp_os_create_vi_manager(Runtime *, MipsContext *);
void recomp_os_vi_set_mode(Runtime *, MipsContext *);
void recomp_os_vi_set_x_scale(Runtime *, MipsContext *);
void recomp_os_vi_set_y_scale(Runtime *, MipsContext *);
void recomp_os_vi_black(Runtime *, MipsContext *);
void recomp_os_vi_set_special_features(Runtime *, MipsContext *);
void recomp_os_vi_set_event(Runtime *, MipsContext *);
void recomp_os_vi_swap_buffer(Runtime *, MipsContext *);
void recomp_os_vi_get_current_framebuffer(Runtime *, MipsContext *);
void recomp_os_vi_get_next_framebuffer(Runtime *, MipsContext *);
void recomp_os_vi_get_current_mode(Runtime *, MipsContext *);

// Cartridge and disk interfaces
void recomp_leo_drive_exist(Runtime *, MipsContext *);
void recomp_os_cart_rom_init(Runtime *, MipsContext *);
void recomp_os_create_speed_param(Runtime *, MipsContext *, uint32_t cart_type, uint32_t dom2_type);
void recomp_os_create_speed_param_handles(Runtime *, MipsContext *, uint32_t cart, uint32_t dom2);
void recomp_os_drive_rom_init(Runtime *, MipsContext *);
void recomp_os_leo_disk_init(Runtime *, MipsContext *, uint32_t handle, uint32_t table_head, uint32_t disk_handle);
void recomp_os_leo_disk_init_legacy(Runtime *, MipsContext *, uint32_t handle, uint32_t table_head,
                                    uint32_t disk_handle);
void recomp_os_leo_disk_init_from_type(Runtime *, MipsContext *, uint32_t type_field, uint32_t table_head,
                                       uint32_t disk_handle);
void recomp_os_epi_read_io(Runtime *, MipsContext *);
void recomp_os_epi_start_dma(Runtime *, MipsContext *);
void recomp_os_create_pi_manager(Runtime *, MipsContext *);
void recomp_os_pi_get_cmd_queue(Runtime *, MipsContext *);
void recomp_os_pi_start_dma(Runtime *, MipsContext *);
void recomp_os_pi_raw_read_io(Runtime *, MipsContext *);
void recomp_os_pi_raw_start_dma_at(Runtime *, MipsContext *, uint32_t rom_base_address);
void recomp_os_epi_raw_start_dma(Runtime *, MipsContext *);
void recomp_os_epi_raw_start_dma_handle(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_epi_raw_start_dma_timing(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_pi_raw_write_io_at(Runtime *, MipsContext *, uint32_t);
void recomp_os_pi_raw_read_io_at(Runtime *, MipsContext *, uint32_t);
void recomp_os_gio_raw_interrupt(Runtime *, MipsContext *);
void recomp_os_epi_raw_write_io(Runtime *, MipsContext *);
void recomp_os_epi_raw_read_io_handle(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_epi_raw_write_io_handle(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_epi_raw_read_io_timing(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_epi_raw_write_io_timing(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_leo_abnormal_resume(Runtime *, MipsContext *, uint32_t, uint32_t, uint32_t);
void recomp_os_leo_abnormal_resume_table(Runtime *, MipsContext *, uint32_t, uint32_t, uint32_t);
void recomp_os_pi_get_status(Runtime *, MipsContext *);

// Serial interface, controllers and saves
void recomp_os_cont_address_crc(Runtime *, MipsContext *);
void recomp_os_cont_data_crc(Runtime *, MipsContext *);
void recomp_os_si_raw_start_dma(Runtime *, MipsContext *);
void recomp_os_si_device_busy(Runtime *, MipsContext *);
void recomp_os_pfs_init_pak(Runtime *, MipsContext *);
void recomp_os_pfs_is_plug(Runtime *, MipsContext *);
void recomp_os_pfs_get_status(Runtime *, MipsContext *);
void recomp_os_sumcalc(Runtime *, MipsContext *);
void recomp_os_id_checksum(Runtime *, MipsContext *);
void recomp_os_check_id(Runtime *, MipsContext *);
void recomp_os_check_id_unoptimized(Runtime *, MipsContext *);
void recomp_os_pfs_select_current_bank(Runtime *, MipsContext *);
void recomp_os_pfs_select_bank(Runtime *, MipsContext *);
void recomp_os_cont_ram_read(Runtime *, MipsContext *);
void recomp_os_cont_ram_write(Runtime *, MipsContext *);
void recomp_os_cont_set_ch(Runtime *, MipsContext *);
void recomp_os_motor_init(Runtime *, MipsContext *);
void recomp_os_motor_start(Runtime *, MipsContext *);
void recomp_os_motor_stop(Runtime *, MipsContext *);
void recomp_os_cont_init(Runtime *, MipsContext *);
void recomp_os_cont_reset(Runtime *, MipsContext *);
void recomp_os_cont_start_read(Runtime *, MipsContext *);
void recomp_os_cont_get_read(Runtime *, MipsContext *);
void recomp_os_cont_start_query(Runtime *, MipsContext *);
void recomp_os_cont_get_query(Runtime *, MipsContext *);
void recomp_os_eeprom_probe(Runtime *, MipsContext *);
void recomp_os_eeprom_long_read(Runtime *, MipsContext *);
void recomp_os_eeprom_long_write(Runtime *, MipsContext *);
void recomp_os_eeprom_read(Runtime *, MipsContext *);
void recomp_os_eeprom_write(Runtime *, MipsContext *);

// Signal and display processors
void recomp_os_rmon_rcp_running(Runtime *, MipsContext *);
void recomp_os_rmon_idle_rcp(Runtime *, MipsContext *);
void recomp_os_rmon_wait_idle(Runtime *, MipsContext *);
void recomp_os_after_pre_nmi(Runtime *, MipsContext *);
void recomp_os_sp_set_pc(Runtime *, MipsContext *);
void recomp_os_sp_get_status(Runtime *, MipsContext *);
void recomp_os_sp_set_status(Runtime *, MipsContext *);
void recomp_os_sp_task_load(Runtime *, MipsContext *);
void recomp_os_sp_task_start_go(Runtime *, MipsContext *);
void recomp_os_sp_task_yield(Runtime *, MipsContext *);
void recomp_os_sp_task_yielded(Runtime *, MipsContext *);
void recomp_os_dp_device_busy(Runtime *, MipsContext *);
void recomp_os_sp_device_busy(Runtime *, MipsContext *);
void recomp_os_dp_set_next_buffer(Runtime *, MipsContext *);
void recomp_os_dp_set_status(Runtime *, MipsContext *);
void recomp_os_dp_get_status(Runtime *, MipsContext *);
void recomp_os_dp_get_counters(Runtime *, MipsContext *);

#ifdef __cplusplus
}
#endif
#endif
