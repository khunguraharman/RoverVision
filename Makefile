CMAKE ?= cmake
BUILD_DIR ?= build
ARGS ?=

.PHONY: all preview
all:
	$(CMAKE) -S . -B "$(BUILD_DIR)"
	+$(CMAKE) --build "$(BUILD_DIR)"

preview: all
	"$(BUILD_DIR)/rovervision-preview" $(ARGS)
