# make test         build LeJIT and run the tests
# make test-trace   the same, built with LEJIT_DEV_TRACE=1
# make format       format the tests with black
# make format-check check the formatting without changing anything
# make clean        remove the builds

# don't print each command before running it
.SILENT:

# PYENV_VERSION lets pyenv find python3.7 when it isn't the default
PYTHON ?= PYENV_VERSION=3.7.17 python3.7
PY = .venv/bin/python

# --force because distutils doesn't rebuild when only a header changes
BUILD_EXT = $(PY) setup.py build_ext --force
# -rx lists the known bugs
RUN_TESTS = $(PY) -m pytest -q -rx tests

.venv/.done:
	echo "Creating .venv"
	$(PYTHON) -m venv --clear .venv
	$(PY) -m pip install -q --disable-pip-version-check pytest black
	touch $@

.PHONY: test
test: .venv/.done
	mkdir -p build/normal
	echo "Building, compiler output in build/normal/build.log"
	LEJIT_DEV_TRACE=0 $(BUILD_EXT) --build-temp build/normal/temp --build-lib build/normal/lib \
		> build/normal/build.log 2>&1 || { cat build/normal/build.log; exit 1; }
	LEJIT_DEV_TRACE=0 PYTHONPATH=build/normal/lib $(RUN_TESTS)

.PHONY: test-trace
test-trace: .venv/.done
	mkdir -p build/trace
	echo "Building with LEJIT_DEV_TRACE=1, compiler output in build/trace/build.log"
	LEJIT_DEV_TRACE=1 $(BUILD_EXT) --build-temp build/trace/temp --build-lib build/trace/lib \
		> build/trace/build.log 2>&1 || { cat build/trace/build.log; exit 1; }
	LEJIT_DEV_TRACE=1 PYTHONPATH=build/trace/lib $(RUN_TESTS)

.PHONY: format
format: .venv/.done
	$(PY) -m black tests

.PHONY: format-check
format-check: .venv/.done
	$(PY) -m black --check --diff tests

.PHONY: clean
clean:
	rm -rf build
