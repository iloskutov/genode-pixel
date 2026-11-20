CONTENT += src/core/board/google_pixel7 \
           src/bootstrap/board/google_pixel7 \
           src/include/hw/spec/arm_64/google_pixel7_board.h \
           include/spec/arm_64/cpu/mmio_access.h

include $(GENODE_DIR)/repos/base-hw/recipes/src/base-hw_content.inc
