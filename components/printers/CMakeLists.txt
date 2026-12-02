# Printer drivers (printer_driver.h): one source file per printer family.
idf_component_register(SRCS "printers.c" "canon_pixma.c" "samsung_qpdl.c" "brother_laser.c" "brother_enc.c" "ipp_usb.c" "pcl.c" "thermal.c"
                       REQUIRES airprint canon_bjl scanner)
