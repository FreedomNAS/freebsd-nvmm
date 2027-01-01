Tell devices when the guest ends or opens a level-triggered interrupt, for
the INTx line of nvmm-pci-passthru.

--- hw/intc/i8259.c.orig
+++ hw/intc/i8259.c
@@ -55,6 +55,19 @@
 PICCommonState *isa_pic;
 static PICCommonState *slave_pic;
 
+static NotifierList resample_notifiers =
+    NOTIFIER_LIST_INITIALIZER(resample_notifiers);
+
+void pic_add_resample_notifier(Notifier *n)
+{
+    notifier_list_add(&resample_notifiers, n);
+}
+
+void pic_notify_resample(void)
+{
+    notifier_list_notify(&resample_notifiers, NULL);
+}
+
 /* return the highest priority found in mask (highest = smallest
    number). Return 8 if no irq */
 static int get_priority(PICCommonState *s, int mask)
@@ -153,6 +166,19 @@
     pic_update_irq(s);
 }
 
+static bool pic_is_level(PICCommonState *s, int irq)
+{
+    return s->ltim || (s->elcr & (1 << irq));
+}
+
+static void pic_eoi(PICCommonState *s, int irq)
+{
+    s->isr &= ~(1 << irq);
+    if (pic_is_level(s, irq)) {
+        pic_notify_resample();
+    }
+}
+
 /* acknowledge interrupt 'irq' */
 static void pic_intack(PICCommonState *s, int irq)
 {
@@ -164,8 +190,10 @@
         s->isr |= (1 << irq);
     }
     /* We don't clear a level sensitive interrupt here */
-    if (!s->ltim && !(s->elcr & (1 << irq))) {
+    if (!pic_is_level(s, irq)) {
         s->irr &= ~(1 << irq);
+    } else if (s->auto_eoi) {
+        pic_notify_resample();
     }
     pic_update_irq(s);
 }
@@ -264,7 +292,7 @@
                 priority = get_priority(s, s->isr);
                 if (priority != 8) {
                     irq = (priority + s->priority_add) & 7;
-                    s->isr &= ~(1 << irq);
+                    pic_eoi(s, irq);
                     if (cmd == 5) {
                         s->priority_add = (irq + 1) & 7;
                     }
@@ -273,7 +301,7 @@
                 break;
             case 3:
                 irq = val & 7;
-                s->isr &= ~(1 << irq);
+                pic_eoi(s, irq);
                 pic_update_irq(s);
                 break;
             case 6:
@@ -282,7 +310,7 @@
                 break;
             case 7:
                 irq = val & 7;
-                s->isr &= ~(1 << irq);
+                pic_eoi(s, irq);
                 s->priority_add = (irq + 1) & 7;
                 pic_update_irq(s);
                 break;
@@ -295,7 +323,11 @@
         switch (s->init_state) {
         case 0:
             /* normal mode */
+            irq = s->imr & ~val & (s->ltim ? 0xff : s->elcr);
             s->imr = val;
+            if (irq) {
+                pic_notify_resample();
+            }
             pic_update_irq(s);
             break;
         case 1:
