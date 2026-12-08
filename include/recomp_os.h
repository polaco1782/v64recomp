#ifndef RECOMP_OS_H
#define RECOMP_OS_H

#include "recomp.h"

#ifdef __cplusplus
extern "C" {
#endif

// SDK calls with no native side effects
void recomp_os_skip(Runtime *, MipsContext *);

// OS initialization
void recomp_os_initialize(Runtime *, MipsContext *);
void recomp_os_initialize_pi_timing(Runtime *, MipsContext *, RecompFunction init_pi_timing);
void recomp_os_initialize_inline_pi_timing(Runtime *, MipsContext *, uint32_t cart_type, uint32_t dom2_type);
void recomp_os_get_mem_size(Runtime *, MipsContext *);

// CPU status and interrupt cause
void recomp_os_get_sr(Runtime *, MipsContext *);
void recomp_os_get_fpc_csr(Runtime *, MipsContext *);
void recomp_os_set_fpc_csr(Runtime *, MipsContext *);
void recomp_os_set_sr(Runtime *, MipsContext *);
void recomp_os_get_cause(Runtime *, MipsContext *);
void recomp_os_set_cause(Runtime *, MipsContext *);

// Interrupts, threads, queues and events
void recomp_os_disable_int(Runtime *, MipsContext *);
void recomp_os_restore_int(Runtime *, MipsContext *);
void recomp_os_set_hw_intr_routine_at(Runtime *, MipsContext *, uint32_t table);
void recomp_os_set_int_mask_at(Runtime *, MipsContext *, uint32_t global_address);
void recomp_os_set_global_int_mask(Runtime *, MipsContext *, uint32_t global_address);
void recomp_os_reset_global_int_mask(Runtime *, MipsContext *, uint32_t global_address);
void recomp_os_create_thread(Runtime *, MipsContext *);
void recomp_os_start_thread(Runtime *, MipsContext *);
void recomp_os_stop_thread(Runtime *, MipsContext *);
void recomp_os_destroy_thread(Runtime *, MipsContext *);
void recomp_os_yield_thread(Runtime *, MipsContext *);
void recomp_os_get_active_queue_at(Runtime *, MipsContext *, uint32_t head);
void recomp_os_enqueue_thread(Runtime *, MipsContext *);
void recomp_os_get_thread_pri(Runtime *, MipsContext *);
void recomp_os_get_thread_id(Runtime *, MipsContext *);
void recomp_os_set_thread_pri(Runtime *, MipsContext *);
void recomp_os_create_mesg_queue(Runtime *, MipsContext *);
void recomp_os_send_mesg(Runtime *, MipsContext *);
void recomp_os_release_access(Runtime *, MipsContext *, uint32_t queue);
void recomp_os_release_access_blocking(Runtime *, MipsContext *, uint32_t queue);
void recomp_os_create_access_queue(Runtime *, MipsContext *, uint32_t initialized, uint32_t queue, uint32_t messages);
void recomp_os_get_access(Runtime *, MipsContext *, uint32_t initialized, uint32_t queue, RecompFunction create);
void recomp_os_get_access_inline(Runtime *, MipsContext *, uint32_t initialized, uint32_t queue, uint32_t messages);
void recomp_os_jam_mesg(Runtime *, MipsContext *);
void recomp_os_recv_mesg(Runtime *, MipsContext *);
void recomp_os_set_event_mesg(Runtime *, MipsContext *);
void recomp_os_create_scheduler(Runtime *, MipsContext *, uint32_t modes, uint32_t worker, uint32_t start_return,
                                RecompFunction vi_manager, RecompFunction start_thread);
void recomp_os_create_scheduler_small_frame(Runtime *, MipsContext *, uint32_t modes, uint32_t worker,
                                            uint32_t start_return, RecompFunction vi_manager,
                                            RecompFunction start_thread);
void recomp_os_sc_add_client(Runtime *, MipsContext *, RecompFunction set_mask);
void recomp_os_sc_get_cmd_queue(Runtime *, MipsContext *);
void recomp_os_sc_remove_client(Runtime *, MipsContext *, RecompFunction set_mask);

// Address translation, caches and memory operations
void recomp_os_virtual_to_physical(Runtime *, MipsContext *);
void recomp_os_get_tlb_hi(Runtime *, MipsContext *);
void recomp_os_probe_tlb(Runtime *, MipsContext *);
void recomp_os_map_tlb(Runtime *, MipsContext *);
void recomp_os_map_tlb_flags(Runtime *, MipsContext *);
void recomp_os_map_tlb_flags_boot(Runtime *, MipsContext *);
void recomp_os_unmap_tlb(Runtime *, MipsContext *);
void recomp_os_unmap_tlb_except_first(Runtime *, MipsContext *);
void recomp_os_unmap_tlb_except_rdb(Runtime *, MipsContext *);
void recomp_os_memcpy(Runtime *, MipsContext *);
void recomp_os_bcopy(Runtime *, MipsContext *);
void recomp_os_memset(Runtime *, MipsContext *);
void recomp_os_bzero(Runtime *, MipsContext *);
void recomp_os_bcmp(Runtime *, MipsContext *);
void recomp_os_strlen(Runtime *, MipsContext *);
void recomp_os_strchr(Runtime *, MipsContext *);

// Clock and timers
void recomp_os_get_count(Runtime *, MipsContext *);
void recomp_os_set_count(Runtime *, MipsContext *);
void recomp_os_get_compare(Runtime *, MipsContext *);
void recomp_os_set_compare(Runtime *, MipsContext *);
void recomp_os_set_timer_intr(Runtime *, MipsContext *, uint32_t counter_address);
void recomp_os_set_timer_intr_minimum(Runtime *, MipsContext *, uint32_t counter_address);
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
void recomp_os_vi_init_ntsc_mpal(Runtime *, MipsContext *, uint32_t contexts, uint32_t current_global, uint32_t ntsc,
                                 uint32_t mpal, uint32_t tv_global, uint32_t saved_tv, uint32_t clock_global,
                                 RecompFunction swap);
void recomp_os_vi_swap_context(Runtime *, MipsContext *, uint32_t);
void recomp_os_vi_swap_context_offset(Runtime *, MipsContext *, uint32_t, uint32_t);
void recomp_os_vi_extend_v_start(Runtime *, MipsContext *, uint32_t offset_global);
void recomp_os_vi_swap_context_gcc(Runtime *, MipsContext *, uint32_t);
void recomp_os_vi_swap_context_offset_gcc(Runtime *, MipsContext *, uint32_t, uint32_t);
void recomp_os_create_vi_manager_with_init(Runtime *, MipsContext *, RecompFunction);
void recomp_os_vi_set_mode(Runtime *, MipsContext *);
void recomp_os_vi_set_x_scale(Runtime *, MipsContext *);
void recomp_os_vi_set_y_scale(Runtime *, MipsContext *);
void recomp_os_vi_black(Runtime *, MipsContext *);
void recomp_os_vi_repeat_line(Runtime *, MipsContext *, uint32_t next_global);
void recomp_os_vi_set_special_features(Runtime *, MipsContext *);
void recomp_os_vi_set_event(Runtime *, MipsContext *);
void recomp_os_vi_swap_buffer(Runtime *, MipsContext *);
void recomp_os_vi_get_current_framebuffer(Runtime *, MipsContext *);
void recomp_os_vi_get_next_framebuffer(Runtime *, MipsContext *);
void recomp_os_vi_get_framebuffer_at(Runtime *, MipsContext *, uint32_t);
void recomp_os_vi_get_current_mode(Runtime *, MipsContext *);

// Cartridge and disk interfaces
void recomp_leo_drive_exist(Runtime *, MipsContext *);
void recomp_leo_create_manager_at(Runtime *, MipsContext *, uint32_t);
void recomp_leo_inactive_manager_at(Runtime *, MipsContext *, uint32_t active);
void recomp_leo_clear_commands_at(Runtime *, MipsContext *, uint32_t command_queue);
void recomp_leo_command_at(Runtime *, MipsContext *, uint32_t reset_called, uint32_t lock_queue, uint32_t clear_flag,
                           uint32_t command_queue);
void recomp_leo_drive_reset_at(Runtime *, MipsContext *, uint32_t pi_handle, RecompFunction write_io);
void recomp_leo_set_reset(Runtime *, MipsContext *, RecompFunction drive_reset);
void recomp_leo_reset_at(Runtime *, MipsContext *, uint32_t queues_created, uint32_t reset_called, uint32_t clear_flag,
                         uint32_t command_queue, uint32_t event_queue, uint32_t reset_command);
void recomp_leo_reset_clear_at(Runtime *, MipsContext *, uint32_t command_queue, uint32_t reply_queue);
void recomp_os_cart_rom_init(Runtime *, MipsContext *);
void recomp_os_cart_rom_init_linked(Runtime *, MipsContext *, uint32_t handle, uint32_t table_head);
void recomp_os_cart_rom_init_linked_legacy(Runtime *, MipsContext *, uint32_t handle, uint32_t table_head);
void recomp_os_create_speed_param(Runtime *, MipsContext *, uint32_t cart_type, uint32_t dom2_type);
void recomp_os_create_speed_param_handles(Runtime *, MipsContext *, uint32_t cart, uint32_t dom2);
void recomp_os_drive_rom_init(Runtime *, MipsContext *);
void recomp_os_drive_rom_init_linked(Runtime *, MipsContext *, uint32_t handle, uint32_t table_head);
void recomp_os_leo_disk_init(Runtime *, MipsContext *, uint32_t handle, uint32_t table_head, uint32_t disk_handle);
void recomp_os_leo_disk_init_legacy(Runtime *, MipsContext *, uint32_t handle, uint32_t table_head,
                                    uint32_t disk_handle);
void recomp_os_leo_disk_init_from_type(Runtime *, MipsContext *, uint32_t type_field, uint32_t table_head,
                                       uint32_t disk_handle);
void recomp_os_epi_link_handle(Runtime *, MipsContext *, uint32_t table_head);
void recomp_os_pi_programmed_io(Runtime *, MipsContext *, RecompFunction acquire, RecompFunction transfer,
                                RecompFunction release);
void recomp_os_epi_read_io(Runtime *, MipsContext *);
void recomp_os_epi_start_dma(Runtime *, MipsContext *);
void recomp_os_flash_init(Runtime *, MipsContext *, uint32_t queue, uint32_t messages, uint32_t handle,
                          uint32_t version, RecompFunction link_handle);
void recomp_os_flash_read_id(Runtime *, MipsContext *);
void recomp_os_flash_get_addr(Runtime *, MipsContext *, uint32_t version);
void recomp_os_flash_read_array(Runtime *, MipsContext *, uint32_t handle);
void recomp_os_flash_read_status(Runtime *, MipsContext *, uint32_t handle, RecompFunction write_io);
void recomp_os_flash_clear_status(Runtime *, MipsContext *, uint32_t handle, RecompFunction write_io);
void recomp_os_flash_all_erase(Runtime *, MipsContext *, uint32_t handle, RecompFunction write_io);
void recomp_os_flash_all_erase_through(Runtime *, MipsContext *, uint32_t handle, RecompFunction write_io);
void recomp_os_flash_sector_erase(Runtime *, MipsContext *, uint32_t handle, RecompFunction write_io);
void recomp_os_flash_sector_erase_through(Runtime *, MipsContext *, uint32_t handle, RecompFunction write_io);
void recomp_os_flash_write_buffer(Runtime *, MipsContext *, uint32_t handle, RecompFunction write_io);
void recomp_os_flash_write_array(Runtime *, MipsContext *, uint32_t handle, uint32_t version, RecompFunction write_io);
void recomp_os_flash_check_erase_end(Runtime *, MipsContext *, RecompFunction read_status, RecompFunction clear_status);
void recomp_os_create_pi_manager(Runtime *, MipsContext *, uint32_t access_initialized, uint32_t access_queue,
                                 RecompFunction create_access);
void recomp_os_pi_get_cmd_queue(Runtime *, MipsContext *);
void recomp_os_pi_start_dma(Runtime *, MipsContext *);
void recomp_os_pi_raw_read_io(Runtime *, MipsContext *);
void recomp_os_pi_raw_start_dma_at(Runtime *, MipsContext *, uint32_t rom_base_address);
void recomp_os_epi_raw_start_dma(Runtime *, MipsContext *);
void recomp_os_epi_raw_start_dma_handle(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_epi_raw_start_dma_timing(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_pi_raw_write_io_at(Runtime *, MipsContext *, uint32_t);
void recomp_os_pi_raw_read_io_at(Runtime *, MipsContext *, uint32_t);
void recomp_os_epi_raw_write_io(Runtime *, MipsContext *);
void recomp_os_epi_raw_read_io_handle(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_epi_raw_write_io_handle(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_epi_raw_read_io_timing(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_epi_raw_write_io_timing(Runtime *, MipsContext *, uint32_t handle_table);
void recomp_os_leo_resume(Runtime *, MipsContext *, uint32_t event_slot);
void recomp_os_leo_resume_table(Runtime *, MipsContext *, uint32_t event_table);
void recomp_os_leo_abnormal_resume(Runtime *, MipsContext *, uint32_t, uint32_t, uint32_t);
void recomp_os_leo_abnormal_resume_table(Runtime *, MipsContext *, uint32_t, uint32_t, uint32_t);
void recomp_os_pi_get_status(Runtime *, MipsContext *);

// Serial interface, controllers and saves
void recomp_os_si_device_busy(Runtime *, MipsContext *);
void recomp_os_si_raw_start_dma(Runtime *, MipsContext *);
void recomp_os_cont_address_crc(Runtime *, MipsContext *);
void recomp_os_cont_data_crc(Runtime *, MipsContext *);
void recomp_os_pfs_init_pak(Runtime *, MipsContext *);
void recomp_os_pfs_init_pak_with_checker(Runtime *, MipsContext *, RecompFunction acquire, RecompFunction get_status,
                                         RecompFunction release, RecompFunction checker);
void recomp_os_pfs_check_pack_id(Runtime *, MipsContext *);
void recomp_os_pfs_check_pack_id_select_bank(Runtime *, MipsContext *);
void recomp_os_pfs_repair_pack_id(Runtime *, MipsContext *);
void recomp_os_pfs_repair_pack_id_select_bank(Runtime *, MipsContext *);
void recomp_os_pfs_get_id(Runtime *, MipsContext *);
void recomp_os_pfs_get_id_select_bank(Runtime *, MipsContext *);
void recomp_os_pfs_repair_id(Runtime *, MipsContext *);
void recomp_os_pfs_checker(Runtime *, MipsContext *);
void recomp_os_pfs_checker_clear_entry(Runtime *, MipsContext *);
void recomp_os_pfs_is_plug(Runtime *, MipsContext *);
void recomp_os_pfs_get_status(Runtime *, MipsContext *);
void recomp_os_pfs_find_file(Runtime *, MipsContext *);
void recomp_os_pfs_find_file_unoptimized(Runtime *, MipsContext *);
void recomp_os_pfs_find_file_checked(Runtime *, MipsContext *);
void recomp_os_pfs_find_file_status(Runtime *, MipsContext *);
void recomp_os_pfs_num_files(Runtime *, MipsContext *);
void recomp_os_pfs_num_files_unoptimized(Runtime *, MipsContext *);
void recomp_os_pfs_num_files_status(Runtime *, MipsContext *);
void recomp_os_pfs_rw_inode(Runtime *, MipsContext *);
void recomp_os_pfs_rw_inode_cached_sdk(Runtime *, MipsContext *);
void recomp_os_pfs_read_write_file(Runtime *, MipsContext *, RecompFunction);
void recomp_os_pfs_read_write_file_unoptimized(Runtime *, MipsContext *);
void recomp_os_pfs_read_write_file_status(Runtime *, MipsContext *);
void recomp_os_pfs_file_state(Runtime *, MipsContext *, RecompFunction);
void recomp_os_pfs_file_state_status(Runtime *, MipsContext *);
void recomp_os_pfs_free_blocks(Runtime *, MipsContext *, RecompFunction);
void recomp_os_pfs_free_blocks_checked(Runtime *, MipsContext *, RecompFunction);
void recomp_os_pfs_allocate_file(Runtime *, MipsContext *);
void recomp_os_pfs_allocate_file_unoptimized(Runtime *, MipsContext *);
void recomp_os_pfs_allocate_file_link_pages(Runtime *, MipsContext *);
void recomp_os_pfs_allocate_file_link_pages_extended_frame(Runtime *, MipsContext *);
void recomp_os_pfs_delete_file(Runtime *, MipsContext *);
void recomp_os_pfs_delete_file_clear_entry(Runtime *, MipsContext *);
void recomp_os_pfs_declare_pages(Runtime *, MipsContext *);
void recomp_os_pfs_declare_pages_clear(Runtime *, MipsContext *);
void recomp_os_pfs_release_pages(Runtime *, MipsContext *);
void recomp_os_pfs_release_pages_with_sum(Runtime *, MipsContext *);
void recomp_os_pfs_clear_page(Runtime *, MipsContext *);
void recomp_os_pfs_block_sum(Runtime *, MipsContext *);
void recomp_os_pfs_block_sum_unoptimized(Runtime *, MipsContext *);
void recomp_os_sumcalc(Runtime *, MipsContext *);
void recomp_os_id_checksum(Runtime *, MipsContext *);
void recomp_os_check_id(Runtime *, MipsContext *);
void recomp_os_check_id_unoptimized(Runtime *, MipsContext *);
void recomp_os_check_id_select_bank(Runtime *, MipsContext *);
void recomp_os_pfs_select_current_bank(Runtime *, MipsContext *);
void recomp_os_pfs_select_bank(Runtime *, MipsContext *);
void recomp_os_cont_ram_read(Runtime *, MipsContext *);
void recomp_os_cont_ram_write(Runtime *, MipsContext *);
void recomp_os_cont_set_ch(Runtime *, MipsContext *);
void recomp_os_cont_set_ch_linked(Runtime *, MipsContext *, uint32_t max_channels, uint32_t last_command,
                                  RecompFunction acquire, RecompFunction release);
void recomp_os_cont_set_ch_linked_frame_32(Runtime *, MipsContext *, uint32_t max_channels, uint32_t last_command,
                                           RecompFunction acquire, RecompFunction release);
void recomp_os_motor_init(Runtime *, MipsContext *);
void recomp_os_motor_start(Runtime *, MipsContext *);
void recomp_os_motor_stop(Runtime *, MipsContext *);
void recomp_os_motor_access(Runtime *, MipsContext *);
void recomp_os_motor_init_legacy(Runtime *, MipsContext *, uint32_t);
void recomp_os_motor_start_legacy(Runtime *, MipsContext *, uint32_t);
void recomp_os_motor_stop_legacy(Runtime *, MipsContext *, uint32_t);
void recomp_os_gbpak_init(Runtime *, MipsContext *);
void recomp_os_gbpak_get_status(Runtime *, MipsContext *);
void recomp_os_gbpak_set_bank(Runtime *, MipsContext *);
void recomp_os_gbpak_read_write(Runtime *, MipsContext *);
void recomp_os_cont_channel_reset(Runtime *, MipsContext *, uint32_t pif, RecompFunction acquire,
                                  RecompFunction release, RecompFunction dma);
void recomp_os_voice_get_status(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, RecompFunction acquire,
                                RecompFunction release, RecompFunction dma);
void recomp_os_voice_set_ad_converter(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, uint32_t last_port,
                                      RecompFunction acquire, RecompFunction status, RecompFunction release,
                                      RecompFunction dma);
void recomp_os_voice_control_gain(Runtime *, MipsContext *, uint32_t gains, RecompFunction set_converter);
void recomp_os_voice_data_crc(Runtime *, MipsContext *);
void recomp_os_voice_read2(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, uint32_t last_port,
                           RecompFunction acquire, RecompFunction status, RecompFunction release, RecompFunction dma);
void recomp_os_voice_read36(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, uint32_t last_port,
                            RecompFunction acquire, RecompFunction status, RecompFunction release, RecompFunction dma);
void recomp_os_voice_write4(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, uint32_t last_port,
                            RecompFunction acquire, RecompFunction status, RecompFunction release, RecompFunction dma);
void recomp_os_voice_write20(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, uint32_t last_port,
                             RecompFunction acquire, RecompFunction status, RecompFunction release, RecompFunction dma);
void recomp_os_voice_check_result(Runtime *, MipsContext *, RecompFunction status, RecompFunction read2);
void recomp_os_voice_init(Runtime *, MipsContext *, uint32_t settings, RecompFunction status, RecompFunction reset,
                          RecompFunction set_converter, RecompFunction write4, RecompFunction check_result);
void recomp_os_voice_clear_dictionary(Runtime *, MipsContext *, RecompFunction status, RecompFunction write4,
                                      RecompFunction check_result);
void recomp_os_voice_mask_dictionary(Runtime *, MipsContext *, RecompFunction status, RecompFunction write20,
                                     RecompFunction check_result);
void recomp_os_voice_set_word(Runtime *, MipsContext *, RecompFunction status, RecompFunction write20,
                              RecompFunction check_result);
void recomp_os_voice_check_word(Runtime *, MipsContext *);
void recomp_os_voice_start_read_data(Runtime *, MipsContext *, RecompFunction status, RecompFunction write4,
                                     RecompFunction check_result);
void recomp_os_voice_stop_read_data(Runtime *, MipsContext *, RecompFunction status, RecompFunction write4,
                                    RecompFunction check_result);
void recomp_os_voice_get_read_data(Runtime *, MipsContext *, uint32_t initial_status, RecompFunction status,
                                   RecompFunction read2, RecompFunction write4, RecompFunction read36);
void recomp_os_eeprom_status_4k(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, RecompFunction dma,
                                RecompFunction receive);
void recomp_os_eeprom_status_dual(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, RecompFunction dma,
                                  RecompFunction receive);
void recomp_os_eeprom_status_checked(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, RecompFunction dma,
                                     RecompFunction receive);
void recomp_os_eeprom_status_zero(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, RecompFunction dma,
                                  RecompFunction receive);
void recomp_os_eeprom_probe_4k(Runtime *, MipsContext *, RecompFunction acquire, RecompFunction status,
                               RecompFunction release);
void recomp_os_eeprom_probe_dual(Runtime *, MipsContext *, RecompFunction acquire, RecompFunction status,
                                 RecompFunction release);
void recomp_os_eeprom_pack_read_4k(Runtime *, MipsContext *, uint32_t pif);
void recomp_os_eeprom_pack_write_4k(Runtime *, MipsContext *, uint32_t pif);
void recomp_os_eeprom_pack_read_stack_16(Runtime *, MipsContext *, uint32_t pif);
void recomp_os_eeprom_pack_write_stack_16(Runtime *, MipsContext *, uint32_t pif);
void recomp_os_eeprom_pack_read_stack_24(Runtime *, MipsContext *, uint32_t pif);
void recomp_os_eeprom_pack_write_stack_24(Runtime *, MipsContext *, uint32_t pif);
void recomp_os_eeprom_4k_block(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, RecompFunction acquire,
                               RecompFunction status, RecompFunction pack, RecompFunction dma, RecompFunction receive,
                               RecompFunction release);
void recomp_os_eeprom_dual_block(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command, RecompFunction acquire,
                                 RecompFunction status, RecompFunction pack, RecompFunction dma, RecompFunction receive,
                                 RecompFunction release);
void recomp_os_eeprom_legacy_dual_read(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command,
                                       RecompFunction acquire, RecompFunction status, RecompFunction pack,
                                       RecompFunction dma, RecompFunction receive, RecompFunction release);
void recomp_os_eeprom_legacy_dual_write(Runtime *, MipsContext *, uint32_t pif, uint32_t last_command,
                                        RecompFunction acquire, RecompFunction status, RecompFunction pack,
                                        RecompFunction dma, RecompFunction receive, RecompFunction release);
void recomp_os_eeprom_sdk_long_read(Runtime *, MipsContext *, RecompFunction transfer);
void recomp_os_eeprom_sdk_long_write(Runtime *, MipsContext *, uint32_t timer, uint32_t queue, uint32_t message,
                                     RecompFunction transfer, RecompFunction set_timer, RecompFunction receive);
void recomp_os_eeprom_long_clocked(Runtime *, MipsContext *, uint32_t timer, uint32_t queue, uint32_t message,
                                   uint32_t clock_rate, RecompFunction transfer, RecompFunction set_timer,
                                   RecompFunction receive);
void recomp_os_eeprom_long_4k(Runtime *, MipsContext *, uint32_t timer, uint32_t queue, uint32_t message,
                              uint32_t clock_rate, RecompFunction transfer, RecompFunction set_timer,
                              RecompFunction receive);
void recomp_os_cont_init(Runtime *, MipsContext *, uint32_t timer_queue, uint32_t timer_message);
void recomp_os_cont_reset(Runtime *, MipsContext *);
void recomp_os_cont_start_read(Runtime *, MipsContext *);
void recomp_os_cont_get_read(Runtime *, MipsContext *);
void recomp_os_cont_start_query(Runtime *, MipsContext *);
void recomp_os_cont_get_query(Runtime *, MipsContext *);

// Signal and display processors
void recomp_os_sp_raw_read_io(Runtime *, MipsContext *);
void recomp_os_sp_raw_write_io(Runtime *, MipsContext *);
void recomp_os_sp_raw_start_dma(Runtime *, MipsContext *);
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
