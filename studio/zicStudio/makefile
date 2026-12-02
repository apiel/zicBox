.PHONY: all build_zic run clean test screenshots

all:
	$(MAKE) -C emu all

build_zic:
	$(MAKE) -C emu build_zic

run:
	$(MAKE) -C emu run

test:
	$(MAKE) -C harness
	$(MAKE) -C ../zicStudioTribeRack test

screenshots:
	$(MAKE) -C emu screenshots

clean:
	$(MAKE) -C emu clean
	$(MAKE) -C harness clean