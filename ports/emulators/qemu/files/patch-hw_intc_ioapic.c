Tell devices when the guest ends or opens a level-triggered interrupt, for
the INTx line of nvmm-pci-passthru.

--- hw/intc/ioapic.c.orig
+++ hw/intc/ioapic.c
@@ -273,6 +273,7 @@
 
             trace_ioapic_clear_remote_irr(n, vector);
             s->ioredtbl[n] = entry & ~IOAPIC_LVT_REMOTE_IRR;
+            pic_notify_resample();
 
             if (!(entry & IOAPIC_LVT_MASKED) && (s->irr & (1 << n))) {
                 ++s->irq_eoi[n];
@@ -371,6 +372,11 @@
     }
 }
 
+static inline bool ioapic_level_open(uint64_t entry)
+{
+    return (entry & IOAPIC_LVT_TRIGGER_MODE) && !(entry & IOAPIC_LVT_MASKED);
+}
+
 static void
 ioapic_mem_write(void *opaque, hwaddr addr, uint64_t val,
                  unsigned int size)
@@ -399,7 +405,8 @@
         default:
             index = (s->ioregsel - IOAPIC_REG_REDTBL_BASE) >> 1;
             if (index >= 0 && index < IOAPIC_NUM_PINS) {
-                uint64_t ro_bits = s->ioredtbl[index] & IOAPIC_RO_BITS;
+                uint64_t old = s->ioredtbl[index];
+                uint64_t ro_bits = old & IOAPIC_RO_BITS;
                 if (s->ioregsel & 1) {
                     s->ioredtbl[index] &= 0xffffffff;
                     s->ioredtbl[index] |= (uint64_t)val << 32;
@@ -412,6 +419,10 @@
                 s->ioredtbl[index] |= ro_bits;
                 s->irq_eoi[index] = 0;
                 ioapic_fix_edge_remote_irr(&s->ioredtbl[index]);
+                if (ioapic_level_open(s->ioredtbl[index]) &&
+                    !ioapic_level_open(old)) {
+                    pic_notify_resample();
+                }
                 ioapic_update_kvm_routes(s);
                 ioapic_service(s);
             }
