#!/usr/bin/env bash
# Linux x86_64 build of ruyijs against the Firefox 160.0 source in firefox/
# (the submodule; FIREFOX_SOURCE overrides the location). Each step is one step
# of ci/linux/build-linux.yml; run them in order on Ubuntu 24.04:
#
#   ci/linux/build.sh deps     apt packages, clang 21 (apt.llvm.org), cbindgen
#   ci/linux/build.sh donor    SpiderMonkey standalone objdir   -> obj/js-linux
#   ci/linux/build.sh shell    dist/js, dist/js-keypath, dist/libruyijs_client.so
#   ci/linux/build.sh bytecode build/bytecode-linux/dist/js-bytecode (optional)
#   ci/linux/build.sh necko    NSS/NSPR, libnecko_core, Neqo and the helper
#                              (tools/build_necko_linux.py --http3; Python 3.14)
#   ci/linux/build.sh wheel    the manylinux wheel                -> wheelhouse/
#   ci/linux/build.sh test     installs the wheel in a fresh venv; ci/smoke_test.py,
#                              ci/atob_check.py, ci/fetch_abort_check.py,
#                              ci/fetch_abort_transfer_check.py, ci/load_timer_check.py,
#                              ci/timer_scale_check.py, ci/selection_check.py,
#                              ci/cascade_collection_check.py, ci/node_getter_check.py,
#                              ci/timer_scaling_check.py,
#                              ci/socks_proxy_check.py,
#                              ci/layout_fingerprint_check.py,
#                              ci/network_smoke.py, ci/proxy_smoke.py,
#                              ci/hello_check.py, ci/engine_check.py,
#                              ci/worker_blob_message_check.py,
#                              ci/dom_id_index_check.py, ci/dom_tag_ns_check.py,
#                              and ci/dom_id_fastpath_check.py
set -euo pipefail
step="${1:?usage: build.sh deps|donor|shell|bytecode|necko|wheel|test}"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$root"
firefox="${FIREFOX_SOURCE:-$root/firefox}"
donor="${RUYIJS_DONOR_OBJ:-$root/obj/js-linux}"
jobs="${JOBS:-$(nproc)}"
LLVM=21
# clang 21 from apt.llvm.org (the deps step); CC, CXX and LLVM_OBJDUMP may name
# another clang 21 installation instead.
export CC="${CC:-clang-$LLVM}" CXX="${CXX:-clang++-$LLVM}"
objdump="${LLVM_OBJDUMP:-llvm-objdump-$LLVM}"
python="${PYTHON:-python3}"

case "$step" in
  deps)
    sudo apt-get update -qq
    sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
      cmake ninja-build pkg-config patchelf libffi-dev zlib1g-dev \
      libfontconfig-dev libfreetype-dev libharfbuzz-dev libssl-dev \
      libwebp-dev liblcms2-dev libstb-dev
    if ! command -v "clang-$LLVM" >/dev/null; then
      curl -fsSL https://apt.llvm.org/llvm.sh -o "$RUNNER_TEMP/llvm.sh"
      sudo bash "$RUNNER_TEMP/llvm.sh" "$LLVM"
    fi
    # llvm-objdump for the donor configure; libclang for the bindgen of Neqo's
    # NSS bindings. NSS's own build.sh runs plain `clang`, so the necko step
    # wants /usr/lib/llvm-21/bin first on PATH (the workflow adds it).
    sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
      "llvm-$LLVM" "libclang-$LLVM-dev"
    command -v cbindgen >/dev/null || cargo install cbindgen --version 0.29.4 --locked
    "clang++-$LLVM" --version | head -1; rustc --version; cbindgen --version; cmake --version | head -1 ;;
  donor)
    # The configuration Starktomy's Linux port (pull request #5) was validated with.
    # configure and make run on the distribution Python (3.12 on Ubuntu 24.04),
    # not on the 3.14 the helper needs.
    mkdir -p "$donor"
    cd "$donor"
    PYTHON3="${DONOR_PYTHON:-/usr/bin/python3}" LLVM_OBJDUMP="$objdump" \
      "$firefox/js/src/configure" --enable-project=js \
      --enable-optimize --disable-debug --disable-tests --disable-jemalloc \
      --enable-shared-js --with-system-zlib
    make -j"$jobs" ;;
  shell)
    "$python" -B tools/build_linux.py --donor-obj "$donor" --jobs "$jobs"
    timeout -k 5s 80s "$python" -B ci/keypath_link_check.py
    ls -l dist/js dist/js-keypath dist/libruyijs_client.so ;;
  bytecode)
    "$python" -B tools/build_linux.py --donor-obj "$donor" --jobs "$jobs" --bytecode-only
    timeout -k 5s 80s "$python" -B ci/bytecode_link_check.py ;;
  necko)
    "$python" -B tools/build_necko_linux.py --firefox-source "$firefox" --jobs "$jobs" --http3
    cat vendor/necko-derived/python/backend.json ;;
  wheel)
    "$python" -m pip install --quiet "setuptools>=77" wheel "packaging>=24"
    "$python" -m pip wheel --no-deps --no-build-isolation -w wheelhouse .
    ls -l wheelhouse ;;
  test)
    # A fresh venv on the distribution Python rather than the 3.14 that built the
    # helper, and no LD_LIBRARY_PATH (setup-python sets one): the bundle must
    # resolve every library itself.
    venv="$RUNNER_TEMP/wheel-test"
    rm -rf "$venv"
    "${TEST_PYTHON:-/usr/bin/python3}" -m venv "$venv"
    "$venv/bin/python" -m pip install --quiet --no-index wheelhouse/*.whl
    cd "$RUNNER_TEMP"
    clean=(env -u PYTHONPATH -u RUYIJS_SHELL -u LD_LIBRARY_PATH)
    runtime="$("${clean[@]}" "$venv/bin/python" -c "import ruyijs; print(ruyijs.get_runtime_path())")"
    {
      (cd "$root" && sha256sum dist/js dist/js-keypath wheelhouse/*.whl)
      (cd "$runtime/.." && sha256sum _runtime/dist/js _runtime/dist/js-keypath)
      if [[ -n "${RUYIJS_BUNDLE_BYTECODE:-}" ]]; then
        (cd "$root" && sha256sum build/bytecode-linux/dist/js-bytecode)
        (cd "$runtime/.." && sha256sum _runtime/dist/js-bytecode)
        (cd "$runtime/.." && sha256sum bytecode/_ruyibc.so)
      fi
    } > "$RUNNER_TEMP/runtime-sha256.txt"
    "${clean[@]}" "$venv/bin/python" -c "import ruyijs; print(ruyijs.__version__, '$runtime')"
    "${clean[@]}" "$runtime/vendor/necko-derived/python/bin/python3" -c \
      "import sys, ssl, necko, ruyijs_necko; print('helper', sys.version.split()[0], ssl.OPENSSL_VERSION)"
    "${clean[@]}" "$venv/bin/python" "$root/ci/smoke_test.py"
    if [[ -n "${RUYIJS_BUNDLE_BYTECODE:-}" ]]; then
      timeout -k 5s 180s "${clean[@]}" "$venv/bin/python" -I -B "$root/ci/bytecode_check.py" \
        2>&1 | tee "$RUNNER_TEMP/bytecode-check.log"
    fi
    timeout -k 5s 120s "${clean[@]}" "$venv/bin/python" "$root/ci/keypath_check.py"
    timeout -k 5s 90s "${clean[@]}" "$venv/bin/python" "$root/ci/keypath_loopback.py" \
      --output "$RUNNER_TEMP/keypath-loopback"
    # The Necko helper starts from bytecode and carries no unusable modules.
    "${clean[@]}" "$venv/bin/python" "$root/ci/helper_check.py"
    # Geometry after a mutation equals a fresh layout of the mutated page.
    "${clean[@]}" "$venv/bin/python" "$root/ci/layout_check.py"
    # Blob Worker postMessage. advance() waits while the child is alive.
    "${clean[@]}" "$venv/bin/python" "$root/ci/worker_blob_message_check.py"
    # getElementById's id index, and document.getElementsByTagNameNS.
    "${clean[@]}" "$venv/bin/python" "$root/ci/dom_id_index_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/dom_tag_ns_check.py"
    # Document querySelector('#id') and HTMLCollection.namedItem id fast paths.
    "${clean[@]}" "$venv/bin/python" "$root/ci/dom_id_fastpath_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/atob_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/fetch_abort_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/fetch_abort_transfer_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/load_timer_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/external_timer_fairness_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/atomic_task_budget_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/coordinate_click_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/timer_scale_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/selection_check.py"
    # Cascade rule index, computed style cache, live collections (#36); narrow
    # node getters (#37); timer queue ordering and scaling (#38).
    "${clean[@]}" "$venv/bin/python" "$root/ci/cascade_collection_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/node_getter_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/timer_scaling_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/socks_proxy_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/layout_fingerprint_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/computed_style_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/hit_test_and_live_range_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/flex_nesting_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/frame_profile_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/cross_origin_window_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/token_list_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/worker_port_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/net_log_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/http_error_capture_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/http_timeout_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/diagnostics_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/native_funnel_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/document_stream_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/css_animation_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/animation_task_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/animation_sampling_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/native_input_trace_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/canvas_missing_glyph_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/frame_focus_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/worker_script_security_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/reflected_lifetime_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/image_source_lifetime_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/nth_selector_performance_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/shadow_layout_cache_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/attribute_map_scaling_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/pointer_hit_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/inline_alignment_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/iframe_monitor_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/pointer_gc_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/form_collection_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/options_collection_check.py" --output "$RUNNER_TEMP/options-collection-check.json"
    "${clean[@]}" "$venv/bin/python" "$root/ci/page_exception_check.py" --output "$RUNNER_TEMP/page-exception-check.json"
    "${clean[@]}" "$venv/bin/python" "$root/ci/skymark_form_check.py" --output "$RUNNER_TEMP/skymark-form-check.json"
    "${clean[@]}" "$venv/bin/python" "$root/ci/document_generation_check.py" --output "$RUNNER_TEMP/document-generation-check.json"
    "${clean[@]}" "$venv/bin/python" "$root/ci/post_reload_check.py" --output "$RUNNER_TEMP/post-reload-check.json"
    "${clean[@]}" "$venv/bin/python" "$root/ci/ordinary_workflow_check.py" --output "$RUNNER_TEMP/ordinary-workflow-check.json"
    "${clean[@]}" "$venv/bin/python" "$root/ci/input_selection_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/mouse_which_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/wall_budget_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/connect_fallback_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/canvas_unpremultiply_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/media_element_members_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/script_full_parse_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/dynamic_script_order_check.py" --output "$RUNNER_TEMP/dynamic-script-order-check.json"
    "${clean[@]}" "$venv/bin/python" "$root/ci/document_current_script_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/webgl_context_attributes_check.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/mouse_event_coordinates_check.py"
    # One real page load through the bundled Necko helper, direct and through
    # a local CONNECT proxy.
    "${clean[@]}" "$venv/bin/python" "$root/ci/network_smoke.py"
    "${clean[@]}" "$venv/bin/python" "$root/ci/proxy_smoke.py"
    # The ClientHello must be Firefox 160's (ci/firefox160-hello.json).
    "${clean[@]}" "$venv/bin/python" "$root/ci/hello_check.py"
    # Several Contexts as sessions of one shared engine process.
    "${clean[@]}" "$venv/bin/python" "$root/ci/engine_check.py" --network ;;
  *)
    echo "unknown step: $step" >&2; exit 1 ;;
esac
