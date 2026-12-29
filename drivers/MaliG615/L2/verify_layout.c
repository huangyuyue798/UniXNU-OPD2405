#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
typedef int spinlock_t;
#define u32 uint32_t
#define u64 uint64_t
#define BIT(n) (1ULL << (n))
#define GENMASK(h, l) (((~0ULL) >> (63 - (h))) & ~((1ULL << (l)) - 1))
#include "/work/repos/opd2405-mainline-src/opd2405-mainline/kernel/drivers/gpu/drm/panthor/panthor_fw.h"

#define P(t, f) printf("%-40s %-24s off=%3zu size=%zu\n", #t, #f, offsetof(struct t, f), sizeof(struct t))
#define PT(t)   printf("%-40s %-24s size=%zu align=%zu\n", #t, "ALL", sizeof(struct t), _Alignof(struct t))

int main(void) {
    PT(panthor_fw_global_control_iface);
    P(panthor_fw_global_control_iface, input_va);
    P(panthor_fw_global_control_iface, output_va);
    P(panthor_fw_global_control_iface, group_num);
    P(panthor_fw_global_control_iface, group_stride);
    PT(panthor_fw_global_input_iface);
    P(panthor_fw_global_input_iface, req);
    P(panthor_fw_global_input_iface, ack_irq_mask);
    P(panthor_fw_global_input_iface, doorbell_req);
    P(panthor_fw_global_input_iface, progress_timer);
    P(panthor_fw_global_input_iface, poweroff_timer);
    P(panthor_fw_global_input_iface, core_en_mask);
    P(panthor_fw_global_input_iface, idle_timer);
    PT(panthor_fw_global_output_iface);
    P(panthor_fw_global_output_iface, ack);
    P(panthor_fw_global_output_iface, doorbell_ack);
    P(panthor_fw_global_output_iface, halt_status);
    PT(panthor_fw_csg_control_iface);
    P(panthor_fw_csg_control_iface, input_va);
    P(panthor_fw_csg_control_iface, output_va);
    P(panthor_fw_csg_control_iface, suspend_size);
    P(panthor_fw_csg_control_iface, protm_suspend_size);
    P(panthor_fw_csg_control_iface, stream_num);
    P(panthor_fw_csg_control_iface, stream_stride);
    PT(panthor_fw_csg_input_iface);
    P(panthor_fw_csg_input_iface, req);
    P(panthor_fw_csg_input_iface, ack_irq_mask);
    P(panthor_fw_csg_input_iface, doorbell_req);
    P(panthor_fw_csg_input_iface, allow_compute);
    P(panthor_fw_csg_input_iface, allow_fragment);
    P(panthor_fw_csg_input_iface, allow_other);
    P(panthor_fw_csg_input_iface, endpoint_req);
    P(panthor_fw_csg_input_iface, endpoint_req2);
    P(panthor_fw_csg_input_iface, suspend_buf);
    P(panthor_fw_csg_input_iface, protm_suspend_buf);
    P(panthor_fw_csg_input_iface, config);
    P(panthor_fw_csg_input_iface, iter_trace_config);
    PT(panthor_fw_csg_output_iface);
    P(panthor_fw_csg_output_iface, ack);
    P(panthor_fw_csg_output_iface, doorbell_ack);
    P(panthor_fw_csg_output_iface, cs_irq_req);
    P(panthor_fw_csg_output_iface, status_state);
    PT(panthor_fw_cs_control_iface);
    P(panthor_fw_cs_control_iface, input_va);
    P(panthor_fw_cs_control_iface, output_va);
    PT(panthor_fw_cs_input_iface);
    P(panthor_fw_cs_input_iface, req);
    P(panthor_fw_cs_input_iface, config);
    P(panthor_fw_cs_input_iface, ack_irq_mask);
    P(panthor_fw_cs_input_iface, ringbuf_base);
    P(panthor_fw_cs_input_iface, ringbuf_size);
    P(panthor_fw_cs_input_iface, heap_start);
    P(panthor_fw_cs_input_iface, heap_end);
    P(panthor_fw_cs_input_iface, ringbuf_input);
    P(panthor_fw_cs_input_iface, ringbuf_output);
    P(panthor_fw_cs_input_iface, instr_config);
    P(panthor_fw_cs_input_iface, instrbuf_base);
    P(panthor_fw_cs_input_iface, instrbuf_offset_ptr);
    PT(panthor_fw_cs_output_iface);
    P(panthor_fw_cs_output_iface, ack);
    P(panthor_fw_cs_output_iface, status_cmd_ptr);
    P(panthor_fw_cs_output_iface, status_wait);
    P(panthor_fw_cs_output_iface, status_blocked_reason);
    P(panthor_fw_cs_output_iface, fault);
    P(panthor_fw_cs_output_iface, fatal);
    PT(panthor_fw_ringbuf_input_iface);
    P(panthor_fw_ringbuf_input_iface, insert);
    P(panthor_fw_ringbuf_input_iface, extract);
    PT(panthor_fw_ringbuf_output_iface);
    P(panthor_fw_ringbuf_output_iface, extract);
    P(panthor_fw_ringbuf_output_iface, active);
    return 0;
}
