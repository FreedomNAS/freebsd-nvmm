Tell devices when the guest ends or opens a level-triggered interrupt, for
the INTx line of nvmm-pci-passthru.

--- include/hw/intc/i8259.h.orig
+++ include/hw/intc/i8259.h
@@ -1,6 +1,8 @@
 #ifndef HW_I8259_H
 #define HW_I8259_H
 
+#include "qemu/notify.h"
+
 /* i8259.c */
 
 typedef struct PICCommonState PICCommonState;
@@ -19,4 +21,14 @@
 int pic_get_output(PICCommonState *s);
 int pic_read_irq(PICCommonState *s);
 
+/*
+ * For a device that cannot tell when its level-triggered line goes down:
+ * notified when the guest ends such an interrupt or opens such a line, here
+ * or in the I/O APIC, before the line is looked at again. Under the BQL.
+ * Opening counts because the I/O APIC ignores a line raised while its entry
+ * is still masked and edge-triggered, as at reset.
+ */
+void pic_add_resample_notifier(Notifier *n);
+void pic_notify_resample(void);
+
 #endif
