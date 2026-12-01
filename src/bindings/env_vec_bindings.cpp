#include "bindings_common.hpp"
#include <memory>

// used by SMBEnvVec, in an anonymous namespace so they stay private to this file
namespace {

// batched frames: (n_envs, H, W, 3) for rgb, (n_envs, H, W) otherwise
static std::vector<size_t> BatchFrameShape(size_t envCount, RenderMode mode) {
    std::vector<size_t> shape = FrameShape(mode);
    shape.insert(shape.begin(), envCount);

    return shape;
}

// batched "NewFrame"
static Frame NewFrameAll(const SMBEnvVec& vec, RenderMode mode) {
    const auto shape = BatchFrameShape(vec.Size(), mode);

    auto* buffer = new uint8_t[vec.Size() * FrameBytesOf(mode)];

    {
        nb::gil_scoped_release release;
        vec.RenderFrameAll(buffer, mode);
    }

    // the capsule needs the GIL, so wrap is done after the release scope
    return Wrap(buffer, shape.size(), shape.data());
}

// batched "FrameInto"
static void FrameAllInto(const SMBEnvVec& vec, Buffer out, RenderMode mode) {
    CheckShape(out, BatchFrameShape(vec.Size(), mode), "batched frames");

    nb::gil_scoped_release release;
    vec.RenderFrameAll(out.data(), mode);
}

static std::vector<size_t> SpriteShape(const Sprite& sprite) {
    return {size_t(sprite.height), size_t(sprite.width), 4}; // rgba
}

// batched "NewSprite"; sprite dimensions can differ between envs
template <typename GetSprites, typename Render>
static std::vector<std::tuple<std::optional<Frame>, int, int>> NewSpriteAll(
    const SMBEnvVec& vec, GetSprites getSprites, Render render
) {
    std::vector<Sprite> bounds = getSprites();
    std::vector<std::unique_ptr<uint8_t[]>> ownedBuffers(vec.Size());
    std::vector<uint8_t*> buffers(vec.Size(), nullptr);

    for (size_t i = 0; i < vec.Size(); i++) {
        if (!bounds[i].exists())
            continue;

        const auto shape = SpriteShape(bounds[i]);
        ownedBuffers[i] = std::make_unique<uint8_t[]>(shape[0] * shape[1] * 4);
        std::memset(ownedBuffers[i].get(), 0, shape[0] * shape[1] * 4); // transparent background
        buffers[i] = ownedBuffers[i].get();
    }

    const std::vector<Sprite> sprites = render(buffers.data());
    std::vector<std::tuple<std::optional<Frame>, int, int>> result;
    result.reserve(vec.Size());

    for (size_t i = 0; i < vec.Size(); i++) {
        if (!sprites[i].exists()) {
            result.emplace_back(std::nullopt, sprites[i].x, sprites[i].y);
            continue;
        }

        const auto shape = SpriteShape(sprites[i]);
        result.emplace_back(
            Wrap(ownedBuffers[i].release(), shape.size(), shape.data()), sprites[i].x, sprites[i].y
        );
    }

    return result;
}

// 1D uint8 array of actions
using Actions = nb::ndarray<const uint8_t, nb::ndim<1>, nb::c_contig, nb::device::cpu>;

// 1D numpy array that takes ownership of a std::vector (moved to the heap, freed by the capsule)
template <typename T>
static nb::ndarray<nb::numpy, T, nb::ndim<1>> WrapVector(std::vector<T> values) {
    auto* owned = new std::vector<T>(std::move(values));

    nb::capsule owner(owned, [](void* p) noexcept {
        delete static_cast<std::vector<T>*>(p);
    });

    return nb::ndarray<nb::numpy, T, nb::ndim<1>>(owned->data(), {owned->size()}, owner);
}

// methods that return arrays of 0/1 flags are exposed as numpy bool
static nb::ndarray<nb::numpy, bool, nb::ndim<1>> WrapFlags(std::vector<uint8_t> flags) {
    auto* owned = new std::vector<uint8_t>(std::move(flags));

    nb::capsule owner(owned, [](void* p) noexcept {
        delete static_cast<std::vector<uint8_t>*>(p);
    });

    return nb::ndarray<nb::numpy, bool, nb::ndim<1>>(
        reinterpret_cast<bool*>(owned->data()), {owned->size()}, owner
    );
}

// (n_envs, 2048) uint8 array, copies every ram view (that you get via envs.GetRAMAll())
static nb::ndarray<nb::numpy, uint8_t, nb::ndim<2>> WrapRAMCopy(std::vector<uint8_t> ram, size_t envCount) {
    auto* owned = new std::vector<uint8_t>(std::move(ram));

    nb::capsule owner(owned, [](void* p) noexcept {
        delete static_cast<std::vector<uint8_t>*>(p);
    });

    return nb::ndarray<nb::numpy, uint8_t, nb::ndim<2>>(
        owned->data(), {envCount, SMBEnvVec::RamSize}, owner
    );
}

} // namespace closure

void BindSMBEnvVec(nb::module_& m) {
    // define class
    nb::class_<SMBEnvVec> vecCls(m, "SMBEnvVec",
        "Batch of independent Super Mario Bros. Environments (Low Level API).\n"
        "Stepped and rendered in parallel when built with OpenMP (see HAS_OPENMP).");

    // methods:
    vecCls
        // lambda init instead of nb::init<>, so errors can be thrown (and warns printed)
        .def("__init__",
            [](SMBEnvVec* self, int envCount) {
                if (envCount <= 0)
                    throw nb::value_error("n_envs must be positive");

                if (!SMBEnvVec::UsesOpenMP()) {
                    nb::module_::import_("warnings").attr("warn")(
                        "smb_native was built without OpenMP, SMBEnvVec will run single-threaded. \n"
                        "Install OpenMP and rebuild for native multi-threading.",
                        nb::handle(PyExc_RuntimeWarning)
                    );
                }

                new (self)SMBEnvVec(static_cast<size_t>(envCount));
            },
            "n_envs"_a,
            "Create `n_envs` environments in a batch, natively managed in C++."
        )

        .def_prop_ro("SIZE_BYTES_ALL",
            [](const SMBEnvVec& vec) {
                return vec.Size() * sizeof(SMBEnv);
            },
            "Total raw state size in bytes across all environments (`n_envs` * `SMBEnv.SIZE_BYTES`)."
        )
        .def_prop_ro("n_envs", &SMBEnvVec::Size,
            "Number of environments, initialized in the constructor."
        )
        .def_static("max_threads", &SMBEnvVec::MaxThreads,
            "Max threads used for stepping and rendering (1 without OpenMP, see OMP_NUM_THREADS)."
        )
        .def("__len__", &SMBEnvVec::Size,
            "Number of environments."
        )

        // reference into the vector (never resized)
        .def("at",
            [](SMBEnvVec& vec, size_t index) -> SMBEnv& {
                return vec.At(index);
            },
            "index"_a,
            nb::rv_policy::reference_internal,
            "Access a single environment (view, not a copy). Raises IndexError if out of range."
        )

        // makes 'for env in envs:' work
        .def("__getitem__",
            [](SMBEnvVec& vec, int64_t index) -> SMBEnv& {
                if (index < 0)
                    index += static_cast<int64_t>(vec.Size()); // python-like negative index

                if (index < 0)
                    throw std::out_of_range("env index out of range");

                return vec.At(static_cast<size_t>(index));
            },
            "index"_a,
            nb::rv_policy::reference_internal,
            "Same as at(), supports negative indices and iteration."
        )

        // overload for slicing to work
        .def("__getitem__",
            [](SMBEnvVec& vec, const nb::slice& slice) {
                // compute() resolves None/negative/out-of-range...
                auto [start, stop, step, slice_length] = slice.compute(vec.Size());

                std::vector<SMBEnv*> selected;
                selected.reserve(slice_length);

                for (size_t i = 0; i < slice_length; ++i) {
                    selected.push_back(
                        &vec.At(static_cast<size_t>(start))
                    );
                    start += step;
                }
                return selected;
            },
            nb::rv_policy::reference_internal,
            "Native Python array slicing."
        )

        .def("__setitem__",
            [](SMBEnvVec& vec, int64_t index, const SMBEnv& env) {
                if (index < 0)
                    index += static_cast<int64_t>(vec.Size()); // python-like negative index

                if (index < 0)
                    throw std::out_of_range("env index out of range");

                vec.SetStateOf(static_cast<size_t>(index), env);
            },
            "index"_a, "env"_a,
            "Copy the full state of `env` into env `index`, in place. Supports negative indices."
        )

        // to avoid pyright warnings when using enumerate(envs)
        .def("__iter__",
            [](SMBEnvVec& vec) {
                // the iterator type is registered once
                return nb::make_iterator(
                    nb::type<SMBEnvVec>(), "SMBEnvVecIterator",
                    vec.begin(), vec.end()
                );
            },
            nb::keep_alive<0, 1>()
        )

        .def("reset_all",
            [](SMBEnvVec& vec, std::string_view preset) {
                const ResetPreset parsed = ParsePreset(preset); // throws before releasing the GIL

                nb::gil_scoped_release release;
                vec.ResetAll(parsed);
            },
            "preset"_a = "TitleScreen",
            nb::sig("def reset_all(self, preset: str = 'TitleScreen') -> None"),
            "Reset every environment to `preset` state: 'ColdBoot', 'TitleScreen' or 'W1L1' ... 'W8L4'.\n\n"
            "Raises:\n    ValueError: If `preset` is invalid."
        )

        .def("reset_all",
            [](SMBEnvVec& vec, nb::sequence presets) {
                if (nb::len(presets) != vec.Size())
                    throw nb::value_error("presets must have exactly one element per environment");

                std::vector<ResetPreset> parsed;
                parsed.reserve(vec.Size());
                for (size_t i = 0; i < vec.Size(); i++)
                    parsed.push_back(ParsePreset(nb::cast<std::string_view>(presets[i])));

                nb::gil_scoped_release release;
                vec.ResetAll(parsed.data());
            },
            "presets"_a,
            nb::sig("def reset_all(self, presets: Sequence[str]) -> None"),
            "Reset each environment to its corresponding preset. `presets` must have one preset name per environment."
        )

        .def("step_all",
            [](SMBEnvVec& vec, Actions actions, int times) {
                if (actions.shape(0) != vec.Size())
                    throw nb::value_error("actions must have exactly one element per environment");

                nb::gil_scoped_release release; // release gil!
                vec.StepAll(actions.data(), times);
            },
            "actions"_a, "times"_a = 1,
            "Advance every env `times` frames; env i holds actions[i] (uint8 Input bitmask) the whole time."
        )

        .def("step_all",
            [](SMBEnvVec& vec, uint8_t action, int times) {
                nb::gil_scoped_release release;
                vec.StepAll(action, times);
            },
            "action"_a, "times"_a = 1,
            nb::sig("def step_all(self, action: int, times: int = 1) -> None"),
            "Advance every env `times` frames, holding the same `action` (uint8 Input bitmask) in each env."
        )

        // rendering:

        // with buffer
        .def("get_frame_all",
            [](const SMBEnvVec& vec, Buffer out, std::string_view mode) {
                FrameAllInto(vec, out, ParseRenderMode(mode));
            },
            nb::arg("out").noconvert(), // avoid silent copies
            "render_mode"_a = "rgb",
            "Render all envs into a preallocated array. Shape (n_envs, H, W, 3) for rgb, (n_envs, H, W) otherwise."
        )

        // without buffer (new frame)
        .def("get_frame_all",
            [](const SMBEnvVec& vec, std::string_view mode) {
                return NewFrameAll(vec, ParseRenderMode(mode));
            },
            "render_mode"_a = "rgb",
            "Render all envs into a new array."
        )

        // returns (rgba image, x, y) for each env
        .def("render_sprite_all",
            [](const SMBEnvVec& vec, int firstSlot, int count) {
                return NewSpriteAll(
                    vec,
                    [&] {
                        std::vector<Sprite> sprites;
                        sprites.reserve(vec.Size());
                        for (size_t i = 0; i < vec.Size(); i++)
                            sprites.push_back(vec.At(i)._GetSprite(firstSlot, count));
                        return sprites;
                    },
                    [&](uint8_t* const* buffers) {
                        return vec.RenderSpriteAll(buffers, firstSlot, count);
                    }
                );
            },
            "first_slot"_a, "count"_a,
            "Render `count` OAM sprites for every env. Returns a list of `(rgba_image, x, y)` tuples; `rgba_image` has shape `(h, w, 4)` or is `None` if not visible."
        )

        // returns (rgba image, x, y) for each env
        .def("render_sprite_mario_all",
            [](const SMBEnvVec& vec) {
                return NewSpriteAll(
                    vec,
                    [&] {
                        std::vector<Sprite> sprites;
                        sprites.reserve(vec.Size());
                        for (size_t i = 0; i < vec.Size(); i++)
                            sprites.push_back(vec.At(i)._GetSpriteMario());
                        return sprites;
                    },
                    [&](uint8_t* const* buffers) {
                        return vec.RenderSpriteMarioAll(buffers);
                    }
                );
            },
            "Returns a list of rendered Mario sprites as `(rgba_image, x, y)` tuples; each image has shape `(h, w, 4)` or is `None` if not visible."
        )

        // zero-copy view, rows are sizeof(SMBEnv) bytes apart
        .def_prop_ro("ram_all",
            [](SMBEnvVec& vec) {
                const size_t shape[2] = { vec.Size(), SMBEnvVec::RamSize };
                const int64_t strides[2] = { static_cast<int64_t>(sizeof(SMBEnv)), 1 };

                return nb::ndarray<nb::numpy, uint8_t, nb::ndim<2>>(
                    vec.At(0).ram, // address where non-contigous ram begins
                    2,
                    shape,
                    nb::find(vec),
                    strides
                );
            },
            "uint8 view of every env's RAM, shape (`n_envs`, 2048). Not contiguous, writable."
        )

        .def("get_ram_all",
            [](const SMBEnvVec& vec) {
                return WrapRAMCopy(vec.GetRAMAll(), vec.Size());
            },
            "Copy of every env's RAM as a new contiguous array, shape (n_envs, 2048) uint8."
        )

        // utilities for RL and such:
        .def("get_mario_state_all",
            [](const SMBEnvVec& vec) { return WrapVector(vec.GetMarioStateAll()); },
            "Raw player state of every env (0x08 = normal, 0x06 = dead, 0x0B = dying, 0x04 = flagpole/axe walk, ...)."
        )
        .def("is_death_state_all",
            [](const SMBEnvVec& vec) { return WrapFlags(vec.IsDeathStateAll()); },
            "numpy bool array, True where Mario is dead, dying or fell in a pit."
        )
        .def("is_win_state_all",
            [](const SMBEnvVec& vec) { return WrapFlags(vec.IsWinStateAll()); },
            "numpy bool array, True where the level was completed (flag/axe touched)."
        )
        .def("get_terminated_all",
            [](const SMBEnvVec& vec) { return WrapFlags(vec.GetTerminatedAll()); },
            "numpy bool array, True where is_death_state() or is_win_state()."
        )
        .def("get_lives_all",
            [](const SMBEnvVec& vec) { return WrapVector(vec.GetLivesAll()); },
            "Remaining lives of every env. (numpy array int32)"
        )
        .def("get_coins_all",
            [](const SMBEnvVec& vec) { return WrapVector(vec.GetCoinsAll()); },
            "Coin count (0-99) of every env. (numpy array int32)"
        )
        .def("get_time_all",
            [](const SMBEnvVec& vec) { return WrapVector(vec.GetTimeAll()); },
            "Remaining level time of every env. (numpy array int32)"
        )
        .def("get_score_all",
            [](const SMBEnvVec& vec) { return WrapVector(vec.GetScoreAll()); },
            "Player's current score of every env. (numpy array int32)"
        )
        .def("get_high_score_all",
            [](const SMBEnvVec& vec) { return WrapVector(vec.GetHighScoreAll()); },
            "Player's high score of every env. (numpy array int32)"
        )
        .def("get_viewport_y_all",
            [](const SMBEnvVec& vec) { return WrapVector(vec.GetViewportYAll()); },
            "Vertical viewport position of every env: 1 = inside, 0 = above, >1 = below. (numpy array int32)"
        )
        .def("get_abs_y_all",
            [](const SMBEnvVec& vec) { return WrapVector(vec.GetAbsYAll()); },
            "Mario's absolute vertical position of every env (and on screen). (numpy array int32)"
        )
        .def("get_abs_x_all",
            [](const SMBEnvVec& vec) { return WrapVector(vec.GetAbsXAll()); },
            "Mario's horizontal position in the level of every env (page * 256 + rel x). (numpy array int32)"
        )
        .def("get_screen_x_all",
            [](const SMBEnvVec& vec) { return WrapVector(vec.GetScreenXAll()); },
            "Mario's horizontal position relative to the screen's left edge, of every env. (numpy array int32)"
        )

        // copy/equals
        .def("copy", &SMBEnvVec::Copy,
            "Return an independent copy of this vector and all its environments."
        )
        .def("__copy__", &SMBEnvVec::Copy,
            "Return an independent copy of this vector and all its environments."
        )

        .def("equals",
            [](const SMBEnvVec& a, const SMBEnvVec& b) {
                return a == b; // memcmp on ram, env by env
            },
            "True if the RAM of every environment matches the other vector's, in order."
        )
        .def("__eq__",
            [](const SMBEnvVec& a, const SMBEnvVec& b) {
                return a == b;
            },
            nb::is_operator(),
            nb::sig("def __eq__(self, arg: object, /) -> bool"),
            "True if the RAM of every environment matches the other vector's, in order."
        )

        .def("set_state_of",
            [](SMBEnvVec& vec, size_t index, const SMBEnv& env) {
                vec.SetStateOf(index, env);
            },
            "index"_a, "env"_a,
            "Copy the full state of `env` into env `index`, in place.\n\n"
            "Raises:\n    IndexError: If `index` is out of range."
        )

        // sequential raw bytes of all envs, no headers
        .def("save_state_all",
            [](const SMBEnvVec& vec) {
                const size_t totalBytes = vec.Size() * sizeof(SMBEnv);
                auto* buffer = new uint8_t[totalBytes];

                {
                    nb::gil_scoped_release release;
                    vec.SaveStateAll(buffer);
                }

                return Wrap(buffer, 1, &totalBytes);
            },
            "Return a new 1D uint8 array containing every env's raw state sequentially (`self.SIZE_BYTES_ALL` bytes)."
        )
        // to buffer
        .def("save_state_all",
            [](const SMBEnvVec& vec, StateOut out) {
                const size_t expected = vec.Size() * sizeof(SMBEnv);

                if (out.size() != expected) {
                    std::string foundEnvs;

                    if (out.size() % sizeof(SMBEnv) == 0)
                        foundEnvs = " (" + std::to_string(out.size() / sizeof(SMBEnv)) + " envs)";

                    throw nb::value_error(
                        ("bytes mismatch upon save_state_all(): found " + std::to_string(out.size()) + foundEnvs +
                         ", expected " + std::to_string(expected) + " (" + std::to_string(vec.Size()) + " envs)").c_str()
                    );
                }

                nb::gil_scoped_release release;
                vec.SaveStateAll(out.data());
            },
            nb::arg("out").noconvert(), // avoid silent copies
            "Dump every env's raw state (`self.SIZE_BYTES_ALL` bytes) sequentially into a preallocated 1D uint8 array."
        )
        // from buffer
        .def("load_state_all",
            [](SMBEnvVec& vec, StateIn state) {
                nb::gil_scoped_release release;
                vec.LoadStateAll(state.data(), state.size());
            },
            nb::arg("state").noconvert(), // avoid silent copies
            "Restore every env's raw state from a 1D uint8 array."
        )
        // from bytes
        .def("load_state_all",
            [](SMBEnvVec& vec, nb::bytes state) {
                const uint8_t* data = reinterpret_cast<const uint8_t*>(state.c_str());
                const size_t size = state.size();

                nb::gil_scoped_release release;
                vec.LoadStateAll(data, size);
            },
            "state"_a,
            "Restore every env's raw state from a bytes object."
        );
}
