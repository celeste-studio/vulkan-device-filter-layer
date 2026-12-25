CC = gcc
CFLAGS = -shared -fPIC -Wall -Wextra -O2 -std=c11
LDFLAGS = -ldl

TARGET = libVkLayer_device_filter.so
SRC = src/device_filter_layer.c

.PHONY: all clean install uninstall

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

clean:
	rm -f $(TARGET)

install: $(TARGET)
	mkdir -p "$(HOME)/.local/share/vulkan/implicit_layer.d"
	cp $(TARGET) "$(HOME)/.local/share/vulkan/implicit_layer.d/"
	cp src/VkLayer_device_filter.json "$(HOME)/.local/share/vulkan/implicit_layer.d/"
	sed -i "s|\"library_path\":.*|\"library_path\": \"$(HOME)/.local/share/vulkan/implicit_layer.d/$(TARGET)\",|" "$(HOME)/.local/share/vulkan/implicit_layer.d/VkLayer_device_filter.json"
	@echo ""
	@echo "Installed to ~/.local/share/vulkan/implicit_layer.d/"
	@echo "Verify: VK_DEVICE_FILTER=1 VK_LAYER_DEVICE_FILTER_AUTO=1 vulkaninfo --summary"

uninstall:
	rm -f "$(HOME)/.local/share/vulkan/implicit_layer.d/$(TARGET)"
	rm -f "$(HOME)/.local/share/vulkan/implicit_layer.d/VkLayer_device_filter.json"
	@echo "Uninstalled from ~/.local/share/vulkan/implicit_layer.d/"
