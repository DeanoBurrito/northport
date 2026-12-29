KERNEL_CXX_SRCS += \
	Status.cpp \
	core/Activation.cpp \
	core/Clock.cpp \
	core/Completion.cpp \
	core/Config.cpp \
	core/CppRuntime.cpp \
	core/Ebr.cpp \
	core/Ipl.cpp \
	core/Jacketed.cpp \
	core/Logging.cpp \
	core/PageAccess.cpp \
	core/PageAlloc.cpp \
	core/Panic.cpp \
	core/Scheduler.cpp \
	core/Smp.cpp \
	core/Time.cpp \
	core/TlbSync.cpp \
	core/UserAccess.cpp \
	core/Vigil.cpp \
	core/Wait.cpp \
	core/Worker.cpp\
	debugger/EnclaveApi.cpp \
	debugger/Event.cpp \
	debugger/Expression.cpp \
	debugger/GdbProtocol.cpp \
	debugger/KernelApi.cpp \
	entry/Allocators.cpp \
	entry/BringUp.cpp \
	entry/ConfigRoot.cpp \
	entry/EfiRuntime.cpp \
	entry/InitProgram.cpp \
	entry/StartAps.cpp \
	io/Packet.cpp \
	lib/Memory.cpp \
	lib/Printf.cpp \
	lib/Time.cpp \
	lib/Units.cpp \
	loader/Elf.cpp \
	loader/Filter.cpp \
	namespace/Handles.cpp \
	namespace/Mounting.cpp \
	namespace/Objects.cpp \
	namespace/PathCache.cpp \
	process/Init.cpp \
	process/Job.cpp \
	process/Process.cpp \
	process/Signals.cpp \
	process/Thread.cpp \
	video/Video.cpp \
	video/Text.cpp \
	vm/Book.cpp \
	vm/Fault.cpp \
	vm/KernelStack.cpp \
	vm/MapBatch.cpp \
	vm/PagerAnon.cpp \
	vm/PagerModule.cpp \
	vm/Pool.cpp \
	vm/SourceSize.cpp \
	vm/Space.cpp \
	vm/Swap.cpp \
	vm/SwapHandles.cpp \
	vm/SwapMemory.cpp \
	vm/Transfer.cpp \
	vm/Util.cpp \
	Fireworks.cpp \
	$(BAKED_CONSTANTS_FILE)

ifeq ($(ENABLE_KERNEL_UBSAN), yes)
	KERNEL_CXX_SRCS += cpp/UBSan.cpp
	KERNEL_CXX_FLAGS += -fsanitize=undefined
endif

ifeq ($(KERNEL_BOOT_PROTOCOL), limine)
	KERNEL_CXX_SRCS += entry/Limine.cpp
else
$(error "Unknown boot protocol: $(KERNEL_BOOT_PROTOCOL), build aborted.")
endif

BAKED_CONSTANTS_FILE = BakedConstants.cpp
UNITY_SOURCE_FILE = $(BUILD_DIR)/kernel/GeneratedUnitySource.cpp
KERNEL_LD_SCRIPT = kernel/$(PLAT_DIR)/Linker.lds
KERNEL_OBJS = $(patsubst \
	%.S, $(BUILD_DIR)/kernel/%.S.$(KERNEL_CXX_FLAGS_HASH).o, $(KERNEL_AS_SRCS)) 
ifeq ($(KERNEL_UNITY_BUILD), yes)
	KERNEL_OBJS += $(patsubst %.cpp, $(UNITY_SOURCE_FILE).$(KERNEL_CXX_FLAGS_HASH).o, $(UNITY_SOURCE_FILE))
	KERNEL_CXX_FLAGS += -Ikernel
else
	KERNEL_OBJS += $(patsubst %.cpp, $(BUILD_DIR)/kernel/%.cpp.$(KERNEL_CXX_FLAGS_HASH).o, $(KERNEL_CXX_SRCS))
endif

$(KERNEL_TARGET): $(KERNEL_OBJS) $(KERNEL_LD_SCRIPT)
	@printf "$(C_BLUE)[Kernel]$(C_RST) Linking ...\n"
	$(LOUD)$(X_LD_BIN) $(KERNEL_OBJS) $(KERNEL_LD_FLAGS) \
		-T $(KERNEL_LD_SCRIPT) -o $(KERNEL_TARGET)
	@printf "$(C_BLUE)[Kernel]$(C_RST) $(C_GREEN)Done.$(C_RST)\n"

.PHONY: $(UNITY_SOURCE_FILE)
$(UNITY_SOURCE_FILE): kernel/$(BAKED_CONSTANTS_FILE)
	@mkdir -p $(@D)
	$(file > $(UNITY_SOURCE_FILE))
	$(foreach S,$(KERNEL_CXX_SRCS),$(file >> $(UNITY_SOURCE_FILE),#include <$(S)>))

$(UNITY_SOURCE_FILE).$(KERNEL_CXX_FLAGS_HASH).o: $(UNITY_SOURCE_FILE)
	@printf "$(C_BLUE)[Kernel]$(C_RST) Compiling unity source file: $<\n"
	@mkdir -p $(@D)
	$(LOUD)$(X_CXX_BIN) $(KERNEL_CXX_FLAGS) -c $< -o $@

.PHONY: kernel/$(BAKED_CONSTANTS_FILE)
kernel/$(BAKED_CONSTANTS_FILE):
	@printf "$(C_BLUE)[Kernel]$(C_RST) Creating source file for build-time kernel constants\n"
	@mkdir -p $(@D)
	@printf "#include <private/Entry.hpp>\n \
		namespace Npk \n\
		{ \n\
			const char* gitHash = \"$(shell git rev-parse HEAD)\"; \n\
			const bool gitDirty = $(shell git diff-index --quiet HEAD --) $(.SHELLSTATUS); \n\
			const char* compileFlags = \"$(KERNEL_CXX_FLAGS)\"; \n\
			const size_t versionMajor = $(KERNEL_VER_MAJOR); \n\
			const size_t versionMinor = $(KERNEL_VER_MINOR); \n\
			const size_t versionRev = $(KERNEL_VER_REVISION); \n\
		}" > kernel/$(BAKED_CONSTANTS_FILE)

$(BUILD_DIR)/kernel/%.S.$(KERNEL_CXX_FLAGS_HASH).o: kernel/%.S
	@printf "$(C_BLUE)[Kernel]$(C_RST) Assembling: $<\n"
	@mkdir -p $(@D)
	$(LOUD)$(X_AS_BIN) $(KERNEL_AS_FLAGS) $< -o $@

$(BUILD_DIR)/kernel/%.cpp.$(KERNEL_CXX_FLAGS_HASH).o: kernel/%.cpp
	@printf "$(C_BLUE)[Kernel]$(C_RST) Compiling: $<\n"
	@mkdir -p $(@D)
	$(LOUD)$(X_CXX_BIN) $(KERNEL_CXX_FLAGS) -c $< -o $@
