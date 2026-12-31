#include "gfx/bitmap_font.hpp"
#include "font_storage_test_support.hpp"
#include "fontloader_test_support.hpp"
#include "pcf_fixture.hpp"
#include "font_corpus.hpp"
#include "gfx/font/default_font.hpp"
#include "gfx/font/FontObject.hpp"
#include "gfx/font/text.hpp"
#include "user/ui_text.hpp"
#include <kernel/user/user.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/kobject/KMemoryBackingObject.hpp>
#include <kernel/kobject/KSurface.hpp>
#include <kernel/kobject/KThreadObject.hpp>
#include <kernel/gfx/screen.hpp>
#include <kernel/object_manager.hpp>
#include <kernel/virtual_memory.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include <syscalls/syscalls.hpp>
#include "sched_test_hooks.hpp"
#include "ob_test_support.hpp"
#include <thread>
#include <vector.hpp>

namespace kernel::gfx::test_hooks {
extern int createFontFailure;
}
namespace {
using namespace kernel::font;
using undos::font::Bytes;
namespace loader = undos::font::loader;
kstd::vector<uint8_t> regular();

TEST_CASE("font descriptors preserve snapshots and isolate formats", "[font][descriptor]") {
  EnsureObjectManagerInitialized();
  auto createdProcess = kernel::CreateKObject<kernel::KProcessObject>(
      kstd::static_string<64>("font-descriptor-process"));
  REQUIRE(createdProcess);
  auto process = *createdProcess;
  // GFX binds DCs to {pid, incarnation}; {0, 0} is the system owner and owns no DC.
  process->pid = 96;
  process->incarnation = 1;
  auto createdThread = kernel::CreateKObject<kernel::KThreadObject>(
      kstd::static_string<64>("font-descriptor-thread"));
  REQUIRE(createdThread);
  auto thread = *createdThread;
  thread->owner_process = process.get();
  test_sched::SetCurrentThread(thread);
  struct Cleanup {
    ~Cleanup() {
      kernel::gfx::test_hooks::createFontFailure = 0;
      test_sched::SetCurrentThread(nullptr);
    }
  } cleanup;
  auto *system = font_system();
  REQUIRE(system);
  uint32_t validation = 0;
  auto face = publish_font_resource(system->faces, regular(), validation);
  REQUIRE(face);
  REQUIRE_FALSE(system->defaults.publish(*face, *face, 12));

  __KRN_GFX_ACQUIREFONT_V1 acquire{};
  acquire.source = FontSource_AcquireSystemDefault;
  acquire.fallback = GlyphFallbackPolicy_FallbackFaceNotdef;
  REQUIRE_FALSE(handle_AcquireFont_V1(static_cast<__KRN_GFX_ACQUIREFONT_V1 &&>(acquire)));
  REQUIRE(acquire.font == 0);
  __KRN_GFX_GETFONTDESCRIPTOR_V1 get{};
  get.font = 0;
  REQUIRE_FALSE(handle_GetFontDescriptor_V1(static_cast<__KRN_GFX_GETFONTDESCRIPTOR_V1 &&>(get)));
  REQUIRE(get.descriptor.generation == acquire.generation);
  auto original = process->handles.Lookup(static_cast<kernel::KHandle>(0))->object.As<FontObject>();
  REQUIRE(original);
  REQUIRE(original->snapshot.regular);
  REQUIRE_FALSE(system->defaults.publish_builtin(
      [](void *, DefaultFont &defaults, UiFont &&candidate) {
        UiFont displaced;
        defaults.commit(static_cast<UiFont &&>(candidate), displaced);
        return kstd::error_code{};
      }, nullptr));
  const auto current = system->defaults.snapshot().generation;
  REQUIRE(current != acquire.generation);

  __KRN_GFX_CREATEFONTINDIRECT_V1 create{};
  create.descriptor = get.descriptor;
  create.basis = 0;
  REQUIRE_FALSE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)));
  REQUIRE(create.generation == acquire.generation);
  auto clone = process->handles.Lookup(static_cast<kernel::KHandle>(create.font))->object.As<FontObject>();
  REQUIRE(clone);
  REQUIRE(clone->snapshot.regular.get() == original->snapshot.regular.get());
  __KRN_GFX_MEASURETEXT_V1 measureOriginal{};
  measureOriginal.font = 0;
  measureOriginal.text = {"Hello", 5};
  REQUIRE_FALSE(handle_MeasureText_V1(static_cast<__KRN_GFX_MEASURETEXT_V1 &&>(measureOriginal)));
  __KRN_GFX_MEASURETEXT_V1 measureClone{};
  measureClone.font = create.font;
  measureClone.text = {"Hello", 5};
  REQUIRE_FALSE(handle_MeasureText_V1(static_cast<__KRN_GFX_MEASURETEXT_V1 &&>(measureClone)));
  REQUIRE(measureClone.extent.advanceWidth == measureOriginal.extent.advanceWidth);
  REQUIRE(measureClone.extent.generation == acquire.generation);
  __KRN_GFX_SETFONTTEXTFORMAT_V1 set{};
  set.font = create.font;
  set.format = {TextStyle_StyleBold, TextLayoutMode_LayoutUniformGrid,
                TextRepertoire_RepertoireTerminal};
  REQUIRE_FALSE(handle_SetFontTextFormat_V1(static_cast<__KRN_GFX_SETFONTTEXTFORMAT_V1 &&>(set)));
  REQUIRE(original->textFormat.load(kstd::memory_order_acquire) == 0);

  __KRN_GFX_CREATEDC_V1 dc{};
  dc.initFlags = DCInitFlags_Memory;
  REQUIRE_FALSE(handle_CreateDC_V1(static_cast<__KRN_GFX_CREATEDC_V1 &&>(dc)));
  __KRN_GFX_SELECTFONT_V1 select{};
  select.dc = dc.handle;
  select.font = 0;
  const auto beforeFirstSelect = process->handles.Size();
  REQUIRE_FALSE(handle_SelectFont_V1(static_cast<__KRN_GFX_SELECTFONT_V1 &&>(select)));
  REQUIRE(select.previousFont == UINT32_MAX);
  REQUIRE(process->handles.Size() == beforeFirstSelect);
  select.font = create.font;
  const auto beforeSecondSelect = process->handles.Size();
  REQUIRE_FALSE(handle_SelectFont_V1(static_cast<__KRN_GFX_SELECTFONT_V1 &&>(select)));
  REQUIRE(process->handles.Size() == beforeSecondSelect + 1);
  const auto previous = select.previousFont;
  REQUIRE(previous != UINT32_MAX);
  const auto previousEntry =
      process->handles.Lookup(static_cast<kernel::KHandle>(previous));
  const auto zeroEntry =
      process->handles.Lookup(static_cast<kernel::KHandle>(0));
  REQUIRE(previousEntry);
  REQUIRE(zeroEntry);
  REQUIRE(previousEntry->object.get() == zeroEntry->object.get());
  __KRN_GFX_GETFONTDESCRIPTOR_V1 previousDesc{};
  previousDesc.font = previous;
  REQUIRE_FALSE(handle_GetFontDescriptor_V1(static_cast<__KRN_GFX_GETFONTDESCRIPTOR_V1 &&>(previousDesc)));
  __KRN_GFX_CREATEFONTINDIRECT_V1 previousClone{};
  previousClone.descriptor = previousDesc.descriptor;
  previousClone.descriptor.fallback = GlyphFallbackPolicy_FallbackBitmapForUnmapped;
  previousClone.basis = previous;
  REQUIRE_FALSE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(previousClone)));
  set.font = previous;
  REQUIRE_FALSE(handle_SetFontTextFormat_V1(static_cast<__KRN_GFX_SETFONTTEXTFORMAT_V1 &&>(set)));
  REQUIRE(original->textFormat.load(kstd::memory_order_acquire) != 0);
  __KRN_GFX_CLOSEFONT_V1 closePrevious{};
  closePrevious.font = previous;
  REQUIRE_FALSE(handle_CloseFont_V1(
      static_cast<__KRN_GFX_CLOSEFONT_V1 &&>(closePrevious)));
  REQUIRE_FALSE(process->handles.Lookup(
      static_cast<kernel::KHandle>(previous)));
  REQUIRE(process->handles.Lookup(static_cast<kernel::KHandle>(0)));
  __KRN_GFX_GETFONTDESCRIPTOR_V1 handleZeroStillValid{};
  handleZeroStillValid.font = 0;
  REQUIRE_FALSE(handle_GetFontDescriptor_V1(
      static_cast<__KRN_GFX_GETFONTDESCRIPTOR_V1 &&>(handleZeroStillValid)));
  auto independent = process->handles.Lookup(static_cast<kernel::KHandle>(previousClone.font))->object.As<FontObject>();
  REQUIRE(independent->textFormat.load(kstd::memory_order_acquire) == 0);
  REQUIRE(independent->fallback == GlyphFallbackPolicy_FallbackBitmapForUnmapped);
  __KRN_GFX_DELETEDC_V1 deleteDc{};
  deleteDc.dc = dc.handle;
  REQUIRE_FALSE(handle_DeleteDC_V1(static_cast<__KRN_GFX_DELETEDC_V1 &&>(deleteDc)));

  const auto count = process->handles.Size();
  create.basis = UINT32_MAX;
  create.descriptor.generation = acquire.generation;
  REQUIRE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)) == kernel::KernelError::Retry);
  REQUIRE(create.font == UINT32_MAX);
  REQUIRE(create.generation == 0);
  REQUIRE(process->handles.Size() == count);
  create.descriptor.generation = UINT32_MAX;
  REQUIRE_FALSE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)));
  REQUIRE(create.generation == current);
  auto fresh = process->handles.Lookup(static_cast<kernel::KHandle>(create.font))->object.As<FontObject>();
  REQUIRE(fresh->bitmap);
  create.descriptor.generation = current;
  REQUIRE_FALSE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)));
  create.descriptor.generation = 0;
  REQUIRE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)) == kernel::KernelError::Retry);

  __KRN_GFX_ACQUIREFONT_V1 builtin{};
  builtin.source = FontSource_AcquireBuiltinBitmap;
  builtin.fallback = GlyphFallbackPolicy_FallbackBitmapForUnmapped;
  REQUIRE_FALSE(handle_AcquireFont_V1(static_cast<__KRN_GFX_ACQUIREFONT_V1 &&>(builtin)));
  __KRN_GFX_GETFONTDESCRIPTOR_V1 builtinDesc{};
  builtinDesc.font = builtin.font;
  REQUIRE_FALSE(handle_GetFontDescriptor_V1(static_cast<__KRN_GFX_GETFONTDESCRIPTOR_V1 &&>(builtinDesc)));
  REQUIRE(builtinDesc.descriptor.source == FontSource_AcquireBuiltinBitmap);
  __KRN_GFX_CREATEFONTINDIRECT_V1 builtinClone{};
  builtinClone.basis = builtin.font;
  builtinClone.descriptor = builtinDesc.descriptor;
  REQUIRE_FALSE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(builtinClone)));
  REQUIRE(builtinClone.generation == builtin.generation);
  REQUIRE(process->handles.Lookup(static_cast<kernel::KHandle>(builtinClone.font))->object.As<FontObject>()->bitmap);

  get.font = UINT32_MAX;
  REQUIRE(handle_GetFontDescriptor_V1(static_cast<__KRN_GFX_GETFONTDESCRIPTOR_V1 &&>(get)) == kernel::KernelError::InvalidHandle);
  REQUIRE(get.descriptor.generation == 0);
  create.basis = 123456;
  REQUIRE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)) == kernel::KernelError::InvalidHandle);
  auto nonFont = process->handles.Allocate(
      kernel::KObjectPtr<kernel::KObject>(thread.get()),
      kernel::ProcessHandleTable::HandleAccess::Read,
      kernel::ProcessHandleTable::HandleFlags::None);
  REQUIRE(nonFont);
  create.basis = static_cast<uint32_t>(*nonFont);
  REQUIRE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)) == kernel::KernelError::InvalidHandle);
  REQUIRE_FALSE(process->handles.Close(*nonFont));
  create.basis = 0;
  create.descriptor.generation = current;
  REQUIRE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)) == kernel::KernelError::InvalidArgument);
  create.descriptor.generation = acquire.generation;
  create.descriptor.source = FontSource_AcquireBuiltinBitmap;
  REQUIRE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)) == kernel::KernelError::InvalidArgument);
  create.descriptor.source = FontSource_AcquireSystemDefault;
  const auto beforeFontFailures = process->handles.Size();
  __KRN_GFX_ACQUIREFONT_V1 invalidAcquire{};
  invalidAcquire.source = static_cast<FontSource>(99);
  invalidAcquire.fallback = GlyphFallbackPolicy_FallbackFaceNotdef;
  REQUIRE(handle_AcquireFont_V1(
              static_cast<__KRN_GFX_ACQUIREFONT_V1 &&>(invalidAcquire)) ==
          kernel::KernelError::InvalidArgument);
  REQUIRE(invalidAcquire.font == UINT32_MAX);
  REQUIRE(invalidAcquire.generation == 0);
  invalidAcquire.source = FontSource_AcquireSystemDefault;
  invalidAcquire.fallback = static_cast<GlyphFallbackPolicy>(99);
  REQUIRE(handle_AcquireFont_V1(
              static_cast<__KRN_GFX_ACQUIREFONT_V1 &&>(invalidAcquire)) ==
          kernel::KernelError::InvalidArgument);
  REQUIRE(invalidAcquire.font == UINT32_MAX);
  REQUIRE(invalidAcquire.generation == 0);

  const auto beforeSelectFailures = process->handles.Size();
  select.font = UINT32_MAX;
  REQUIRE(handle_SelectFont_V1(
              static_cast<__KRN_GFX_SELECTFONT_V1 &&>(select)) ==
          kernel::KernelError::InvalidHandle);
  REQUIRE(select.previousFont == UINT32_MAX);
  select.font = 0;
  select.dc = UINT32_MAX;
  REQUIRE(handle_SelectFont_V1(
              static_cast<__KRN_GFX_SELECTFONT_V1 &&>(select)) ==
          kernel::KernelError::InvalidHandle);
  REQUIRE(select.previousFont == UINT32_MAX);
  REQUIRE(process->handles.Size() == beforeSelectFailures);
  REQUIRE(process->handles.Size() == beforeFontFailures);

  const auto beforeInvalid = process->handles.Size();
  create.descriptor.format.style = static_cast<TextStyle>(99);
  REQUIRE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)) == kernel::KernelError::InvalidArgument);
  create.descriptor.format.style = TextStyle_StyleRegular;
  create.descriptor.fallback = static_cast<GlyphFallbackPolicy>(99);
  REQUIRE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)) == kernel::KernelError::InvalidArgument);
  create.descriptor.fallback = GlyphFallbackPolicy_FallbackFaceNotdef;
  create.descriptor.source = static_cast<FontSource>(99);
  REQUIRE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)) == kernel::KernelError::InvalidArgument);
  REQUIRE(create.font == UINT32_MAX);
  REQUIRE(create.generation == 0);
  REQUIRE(process->handles.Size() == beforeInvalid);
  create.descriptor.source = FontSource_AcquireSystemDefault;
  const auto beforeFailures = process->handles.Size();
  const auto refs = original->snapshot.regular->references();
  for (int failure : {1, 2}) {
    kernel::gfx::test_hooks::createFontFailure = failure;
    REQUIRE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)) == kernel::KernelError::OutOfMemory);
    REQUIRE(create.font == UINT32_MAX);
    REQUIRE(create.generation == 0);
    REQUIRE(process->handles.Size() == beforeFailures);
    REQUIRE(original->snapshot.regular->references() == refs);
  }
  kernel::gfx::test_hooks::createFontFailure = 0;
  REQUIRE_FALSE(process->handles.Close(static_cast<kernel::KHandle>(0)));
  __KRN_GFX_GETFONTMETRICS_V1 retained{};
  retained.font = previousClone.font;
  REQUIRE_FALSE(handle_GetFontMetrics_V1(static_cast<__KRN_GFX_GETFONTMETRICS_V1 &&>(retained)));
  REQUIRE(retained.metrics.generation == acquire.generation);
}

TEST_CASE("generation zero is checked for an existing font", "[font][descriptor]") {
  EnsureObjectManagerInitialized();
  auto processResult = kernel::CreateKObject<kernel::KProcessObject>(
      kstd::static_string<64>("font-generation-zero-process"));
  auto threadResult = kernel::CreateKObject<kernel::KThreadObject>(
      kstd::static_string<64>("font-generation-zero-thread"));
  REQUIRE(processResult);
  REQUIRE(threadResult);
  auto process = *processResult;
  auto thread = *threadResult;
  thread->owner_process = process.get();
  test_sched::SetCurrentThread(thread);
  struct Cleanup {
    ~Cleanup() { test_sched::SetCurrentThread(nullptr); }
  } cleanup;
  FaceRegistry registry;
  DefaultFont initial(registry);
  auto created = kernel::CreateAnonymousKObject<FontObject>();
  REQUIRE(created);
  auto font = *created;
  font->snapshot = initial.snapshot();
  font->generation = font->snapshot.generation;
  REQUIRE(font->generation == 0);
  auto handle = process->handles.Allocate(
      kernel::KObjectPtr<kernel::KObject>(font.get()),
      kernel::ProcessHandleTable::HandleAccess::Read |
          kernel::ProcessHandleTable::HandleAccess::Write,
      kernel::ProcessHandleTable::HandleFlags::None);
  REQUIRE(handle);
  REQUIRE(static_cast<uint32_t>(*handle) == 0);
  __KRN_GFX_CREATEFONTINDIRECT_V1 create{};
  create.basis = 0;
  create.descriptor.source = FontSource_AcquireSystemDefault;
  create.descriptor.fallback = GlyphFallbackPolicy_FallbackFaceNotdef;
  create.descriptor.generation = 0;
  REQUIRE_FALSE(handle_CreateFontIndirect_V1(static_cast<__KRN_GFX_CREATEFONTINDIRECT_V1 &&>(create)));
  REQUIRE(create.generation == 0);
}

kstd::vector<uint8_t> decode(const uint8_t *data, size_t size) {
  loader::DecodeError error{};
  auto output = decode_to_kernel(Bytes{data, size}, error);
  REQUIRE(error == loader::DecodeError::None);
  return output;
}

kstd::vector<uint8_t> regular() {
  return decode(font_fixture::SourceSans3_Regular, sizeof(font_fixture::SourceSans3_Regular));
}
kstd::vector<uint8_t> bold() {
  return decode(font_fixture::SourceSans3_Bold, sizeof(font_fixture::SourceSans3_Bold));
}

struct Counted : RefCounted {
  explicit Counted(int &live) : live_(live) { ++live_; }
  ~Counted() { --live_; }
  int &live_;
};
} // namespace

TEST_CASE("intrusive reference releases on last drop", "[font][face]") {
  int live = 0;
  {
    auto a = make_ref<Counted>(live);
    REQUIRE(live == 1);
    auto b = a;
    a.reset();
    REQUIRE(live == 1);
  }
  REQUIRE(live == 0);
}

TEST_CASE("face registry publishes, resolves and closes", "[font][face]") {
  FaceRegistry registry;
  uint32_t validation = 0;
  auto handle = publish_font_resource(registry, regular(), validation);
  REQUIRE(handle.has_value());
  auto face = registry.acquire(*handle);
  REQUIRE(face);
  REQUIRE(face->glyphCount() > 0);
  REQUIRE(registry.close(*handle) == kstd::error_code{});
  REQUIRE_FALSE(registry.acquire(*handle));
  REQUIRE(registry.close(*handle) != kstd::error_code{});
  REQUIRE(face->glyphCount() > 0);
  face.reset();
  REQUIRE(registry.bytes() == 0);

  kstd::vector<uint8_t> junk;
  junk.resize(64);
  REQUIRE_FALSE(publish_font_resource(registry, static_cast<kstd::vector<uint8_t> &&>(junk), validation).has_value());
}

TEST_CASE("font upload accepts a small bitmap resource and validates at commit",
          "[font][upload][bitmap]") {
  using namespace undos::font;
  constexpr uint32_t maskOffset = BitmapHeaderSize + BitmapGlyphSize + CmapSize;
  constexpr uint32_t resourceSize = maskOffset + 4;
  static_assert(resourceSize < PayloadStart);
  uint8_t bytes[resourceSize]{};
  auto put = [&](uint32_t offset, uint32_t value) { write_u32(bytes + offset, value); };
  put(0, BitmapMagic);
  put(4, BitmapVersion);
  put(8, BitmapHeaderSize);
  put(12, resourceSize);
  put(16, 1);
  put(20, 1);
  put(24, 12);
  put(28, 9);
  put(32, 3);
  put(40, BitmapHeaderSize);
  put(44, BitmapHeaderSize + BitmapGlyphSize);
  put(48, maskOffset);
  put(52, 1);
  put(56, UINT32_MAX);
  put(BitmapHeaderSize, 1);
  put(BitmapHeaderSize + 8, 1);
  put(BitmapHeaderSize + 12, 1);
  put(BitmapHeaderSize + 16, 1);
  put(BitmapHeaderSize + 20, 1);
  put(BitmapHeaderSize + 24, maskOffset);
  put(BitmapHeaderSize + 28, 1);
  put(BitmapHeaderSize + BitmapGlyphSize, 'A');
  put(BitmapHeaderSize + BitmapGlyphSize + 4, 'A');
  bytes[maskOffset] = 0x80;
  REQUIRE(validate({bytes, sizeof(bytes)}) == Error::None);

  EnsureObjectManagerInitialized();
  FaceRegistry registry;
  ResourceBudget uploadBudget;
  ResourceTable uploads;
  REQUIRE_FALSE(uploads.begin(uploadBudget, BitmapHeaderSize - 4));
  REQUIRE_FALSE(uploads.begin(uploadBudget, BitmapHeaderSize + 1));
  const auto upload = uploads.begin(uploadBudget, resourceSize);
  REQUIRE(upload);
  REQUIRE(uploadBudget.used() == resourceSize);
  REQUIRE(uploads.append(*upload, 0, bytes, 60) == kstd::error_code{});
  uint32_t validation = 0;
  const auto incomplete = uploads.commit(*upload, registry, validation);
  REQUIRE_FALSE(incomplete);
  REQUIRE(incomplete.error() == kernel::KernelError::InvalidState);
  REQUIRE(uploads.append(*upload, 60, bytes + 60, resourceSize - 60) ==
          kstd::error_code{});
  const auto committed = uploads.commit(*upload, registry, validation);
  REQUIRE(committed);
  REQUIRE(validation == static_cast<uint32_t>(Error::None));
  REQUIRE(uploadBudget.used() == 0);
  auto face = registry.acquire(uploads.registry_handle(*committed));
  REQUIRE(face);
  REQUIRE(face->isBitmap());
  REQUIRE(face->glyphFor('A') == 0);
  REQUIRE(face->hasGlyphFor('A'));
  REQUIRE(face->bitmapView().glyph(0).mask.data[0] == 0x80);
  REQUIRE(uploads.close(*committed) == kstd::error_code{});
  face.reset();
  REQUIRE(uploads.bytes() == 0);
  REQUIRE(registry.bytes() == 0);

  for (const bool truncated : {false, true}) {
    uint8_t invalid[resourceSize]{};
    for (size_t i = 0; i < sizeof(bytes); ++i) invalid[i] = bytes[i];
    const uint32_t size = truncated ? maskOffset : resourceSize;
    if (truncated)
      write_u32(invalid + 12, size);
    else
      write_u32(invalid, 0);
    const auto bad = uploads.begin(uploadBudget, size);
    REQUIRE(bad);
    REQUIRE(uploads.append(*bad, 0, invalid, size) == kstd::error_code{});
    const auto rejected = uploads.commit(*bad, registry, validation);
    REQUIRE_FALSE(rejected);
    REQUIRE(rejected.error() == kernel::KernelError::InvalidResource);
    REQUIRE(validation == static_cast<uint32_t>(
        truncated ? Error::InvalidDirectory : Error::InvalidHeader));
    REQUIRE(uploadBudget.used() == 0);
    REQUIRE(uploads.bytes() == 0);
    REQUIRE(registry.bytes() == 0);
  }
  uint8_t shortUft[HeaderSize]{};
  write_u32(shortUft, Magic);
  const auto shortUpload = uploads.begin(uploadBudget, sizeof(shortUft));
  REQUIRE(shortUpload);
  REQUIRE(uploads.append(*shortUpload, 0, shortUft, sizeof(shortUft)) ==
          kstd::error_code{});
  const auto shortCommit = uploads.commit(*shortUpload, registry, validation);
  REQUIRE_FALSE(shortCommit);
  REQUIRE(shortCommit.error() == kernel::KernelError::InvalidResource);
  REQUIRE(validation == static_cast<uint32_t>(Error::InvalidSize));
  REQUIRE(uploadBudget.used() == 0);
  REQUIRE(uploads.bytes() == 0);
}

TEST_CASE("fixed PCF fonts realize and draw through shared USER and GFX masks", "[font][face][bitmap]") {
  pcf_fixture::Fixture fixture;
  const auto file = fixture.build();
  loader::DecodeError decodeError{};
  auto resource = decode_to_kernel({file.data(), file.size()}, decodeError);
  REQUIRE(decodeError == loader::DecodeError::None);

  FaceRegistry registry;
  uint32_t validation = 0;
  const auto handle = publish_font_resource(registry, static_cast<kstd::vector<uint8_t> &&>(resource),
                                            validation);
  REQUIRE(handle);
  const auto face = registry.acquire(*handle);
  REQUIRE(face);
  REQUIRE(face->isBitmap());
  REQUIRE(face->bitmapPpem() == 12);
  REQUIRE(face->glyphFor('A') == 1);
  REQUIRE(face->glyphFor('B') == 2);
  REQUIRE(face->glyphFor('C') == 0);
  REQUIRE(face->hasGlyphFor('A'));
  REQUIRE_FALSE(face->hasGlyphFor('C'));
  REQUIRE(should_use_bitmap_fallback(*face, 'C', true));
  REQUIRE_FALSE(should_use_bitmap_fallback(*face, 'C', false));

  auto realization = Realization::create(face, 12, HintPolicy::Hinted);
  REQUIRE(realization);
  REQUIRE_FALSE((*realization)->hinting());
  REQUIRE(face->fontProgram().runs() == 0);
  REQUIRE_FALSE(Realization::create(face, 13, HintPolicy::Hinted));
  undos::font::PixelLineMetrics line{};
  REQUIRE((*realization)->lineMetrics(line) == kstd::error_code{});
  const auto bitmap = face->bitmapView();
  REQUIRE(line.ascent == bitmap.ascent());
  REQUIRE(line.descent == bitmap.descent());
  REQUIRE(line.lineGap == bitmap.lineGap());
  REQUIRE(line.height == line.ascent + line.descent + line.lineGap);
  GlyphMeasurement measured{};
  REQUIRE((*realization)->measure(face->glyphCount(), measured) == kernel::KernelError::InvalidArgument);
  const auto invalid = (*realization)->glyph(face->glyphCount());
  REQUIRE_FALSE(invalid);
  REQUIRE(invalid.error() == kernel::KernelError::InvalidArgument);
  REQUIRE((*realization)->stats().renders == 0);
  REQUIRE((*realization)->measure(1, measured) == kstd::error_code{});
  REQUIRE(measured.left == -1);
  REQUIRE(measured.top == 3);
  REQUIRE(measured.width == 4);
  REQUIRE(measured.height == 4);
  REQUIRE(measured.advance == 5);
  TextRun run;
  REQUIRE(layout_text(**realization, "AB", 2, run) == kstd::error_code{});
  REQUIRE(run.width == 11);
  REQUIRE(run.glyphs.size() == 2);
  REQUIRE(run.glyphs[0]->bits[0] == 0x90);
  REQUIRE(run.glyphs[1]->bits[0] == 0xa8);
  REQUIRE((*realization)->stats().renders == 2);
  REQUIRE((*realization)->stats().fallbacks == 0);
  kstd::vector<uint8_t> gfxSurface;
  gfxSurface.resize(40 * 24);
  for (size_t i = 0; i < gfxSurface.size(); ++i) gfxSurface[i] = 255;
  int32_t pen = 4;
  uint32_t gfxInk = 0;
  for (const auto &glyph : run.glyphs) {
    for (uint32_t row = 0; row < glyph->height; ++row)
      for (uint32_t column = 0; column < glyph->width; ++column) {
        if (!(glyph->bits[static_cast<size_t>(row) * glyph->stride + column / 8] &
              (0x80u >> (column & 7)))) continue;
        const int32_t x = pen + glyph->left + static_cast<int32_t>(column);
        const int32_t y = 10 - glyph->top + static_cast<int32_t>(row);
        REQUIRE(x >= 0);
        REQUIRE(y >= 0);
        REQUIRE(x < 40);
        REQUIRE(y < 24);
        gfxSurface[static_cast<size_t>(y * 40 + x)] = 0;
        ++gfxInk;
      }
    pen += glyph->advance;
  }
  REQUIRE(gfxInk > 0);

  DefaultFont defaults(registry);
  REQUIRE(defaults.publish(*handle, *handle, 12, false) != kstd::error_code{});
  REQUIRE_FALSE(defaults.snapshot());
  REQUIRE(defaults.publish(*handle, *handle, 13, true) != kstd::error_code{});
  REQUIRE_FALSE(defaults.snapshot());
  REQUIRE(defaults.publish(*handle, *handle, 12, true) == kstd::error_code{});
  REQUIRE(defaults.publish(*handle, *handle, 13) != kstd::error_code{});
  REQUIRE(defaults.snapshot());
  const auto outlineHandle = publish_font_resource(registry, regular(), validation);
  REQUIRE(outlineHandle);
  DefaultFont bitmapBackend(registry);
  REQUIRE(bitmapBackend.publish(*outlineHandle, *outlineHandle, 12, true) != kstd::error_code{});
  REQUIRE_FALSE(bitmapBackend.snapshot());
  UiFont snapshot = defaults.snapshot();
  UiFontHandle font = UiFontHandle::adopt(static_cast<UiFont &&>(snapshot));
  auto ui = kernel::user::UiText::of(static_cast<UiFontHandle &&>(font));
  ui.prewarm("AB", 2);
  REQUIRE(ui.uses_default_font("AB", 2, false));
  uint32_t paintedSpans = 0;
  kstd::vector<uint8_t> uiSurface;
  uiSurface.resize(40 * 24);
  for (size_t i = 0; i < uiSurface.size(); ++i) uiSurface[i] = 255;
  ui.draw(4, 5, "AB", 2, false, 1, 0, false,
          [&](int32_t left, int32_t top, int32_t right, int32_t bottom, uint32_t color) {
            REQUIRE(left < right);
            REQUIRE(top < bottom);
            REQUIRE(left >= 0);
            REQUIRE(top >= 0);
            REQUIRE(right <= 40);
            REQUIRE(bottom <= 24);
            REQUIRE(color == 1);
            ++paintedSpans;
            for (int32_t y = top; y < bottom; ++y)
              for (int32_t x = left; x < right; ++x)
                uiSurface[static_cast<size_t>(y * 40 + x)] = static_cast<uint8_t>(color);
          });
  REQUIRE(paintedSpans > 0);
  uint32_t uiInk = 0;
  for (const auto pixel : uiSurface) uiInk += pixel == 1;
  REQUIRE(uiInk > 0);
}

TEST_CASE("realizations retain bitmap and TrueType bytes after face handles close", "[font][face]") {
  pcf_fixture::Fixture fixture;
  const auto file = fixture.build();
  loader::DecodeError decodeError{};
  auto bitmapBytes = decode_to_kernel({file.data(), file.size()}, decodeError);
  REQUIRE(decodeError == loader::DecodeError::None);

  FaceRegistry registry;
  uint32_t validation = 0;
  auto bitmapHandle = publish_font_resource(registry, static_cast<kstd::vector<uint8_t> &&>(bitmapBytes), validation);
  auto ttfHandle = publish_font_resource(registry, regular(), validation);
  REQUIRE(bitmapHandle);
  REQUIRE(ttfHandle);
  auto bitmapFace = registry.acquire(*bitmapHandle);
  auto ttfFace = registry.acquire(*ttfHandle);
  const auto ttfGlyph = ttfFace->glyphFor('A');
  auto bitmap = Realization::create(bitmapFace, 12, HintPolicy::Hinted);
  auto ttf = Realization::create(ttfFace, 16, HintPolicy::Hinted);
  REQUIRE(bitmap);
  REQUIRE(ttf);
  REQUIRE(registry.close(*bitmapHandle) == kstd::error_code{});
  REQUIRE(registry.close(*ttfHandle) == kstd::error_code{});
  bitmapFace.reset();
  ttfFace.reset();
  REQUIRE(registry.bytes() > 0);

  auto bitmapMask = (*bitmap)->glyph(1);
  auto ttfMask = (*ttf)->glyph(ttfGlyph);
  REQUIRE(bitmapMask);
  REQUIRE(ttfMask);
  REQUIRE((*bitmapMask)->bits[0] == 0x90);
  REQUIRE((*ttfMask)->width > 0);
  (*bitmap).reset();
  (*ttf).reset();
  REQUIRE(registry.bytes() == 0);
  REQUIRE((*bitmapMask)->bits[0] == 0x90);
  REQUIRE((*ttfMask)->bits.size() > 0);
}

TEST_CASE("PCF default character and encoded glyph zero remain addressable", "[font][face][bitmap]") {
  pcf_fixture::Fixture fixture;
  pcf_fixture::write16(fixture.get(pcf_fixture::EncodingTable), 12, 0x41, false);
  pcf_fixture::write16(fixture.get(pcf_fixture::EncodingTable), 14, 0, false);
  const auto file = fixture.build();
  loader::DecodeError decodeError{};
  auto resource = decode_to_kernel({file.data(), file.size()}, decodeError);
  REQUIRE(decodeError == loader::DecodeError::None);
  undos::font::BitmapResourceView bitmap({resource.data(), resource.size()});
  REQUIRE(bitmap.defaultGlyph() == 0);

  FaceRegistry registry;
  uint32_t validation = 0;
  const auto handle = publish_font_resource(registry, static_cast<kstd::vector<uint8_t> &&>(resource),
                                            validation);
  REQUIRE(handle);
  const auto face = registry.acquire(*handle);
  REQUIRE(face);
  REQUIRE(face->glyphFor('A') == 0);
  REQUIRE(face->hasGlyphFor('A'));
  REQUIRE(face->glyphFor('Z') == 0);
  REQUIRE_FALSE(face->hasGlyphFor('Z'));
  REQUIRE_FALSE(should_use_bitmap_fallback(*face, 'A', true));
  REQUIRE(should_use_bitmap_fallback(*face, 'Z', true));
  REQUIRE_FALSE(should_use_bitmap_fallback(*face, 'Z', false));

  pcf_fixture::Fixture noDefault;
  pcf_fixture::write16(noDefault.get(pcf_fixture::EncodingTable), 12, 0xffff, false);
  const auto noDefaultFile = noDefault.build();
  auto noDefaultResource = decode_to_kernel({noDefaultFile.data(), noDefaultFile.size()}, decodeError);
  REQUIRE(decodeError == loader::DecodeError::None);
  const auto noDefaultHandle =
      publish_font_resource(registry, static_cast<kstd::vector<uint8_t> &&>(noDefaultResource), validation);
  REQUIRE(noDefaultHandle);
  const auto noDefaultFace = registry.acquire(*noDefaultHandle);
  REQUIRE(noDefaultFace->glyphFor('Z') == 0);
  REQUIRE_FALSE(noDefaultFace->hasGlyphFor('Z'));
}

TEST_CASE("PCF default resolution remains distinct from explicit mappings in GFX and UI",
          "[font][face][bitmap]") {
  pcf_fixture::Fixture fixture;
  auto &encoding = fixture.get(pcf_fixture::EncodingTable);
  pcf_fixture::write16(encoding, 12, 0x42, false);
  pcf_fixture::write16(encoding, 14, 0, false);
  pcf_fixture::write16(encoding, 16, 2, false);
  auto &metrics = fixture.get(pcf_fixture::MetricsTable);
  pcf_fixture::write16(metrics, 14, 5, false);
  pcf_fixture::write16(metrics, 16, static_cast<uint16_t>(-1), false);
  pcf_fixture::write16(metrics, 38, static_cast<uint16_t>(-1), false);
  pcf_fixture::write16(metrics, 40, 4, false);
  const auto file = fixture.build();
  loader::DecodeError decodeError{};
  auto resource = decode_to_kernel({file.data(), file.size()}, decodeError);
  REQUIRE(decodeError == loader::DecodeError::None);

  FaceRegistry registry;
  uint32_t validation = 0;
  const auto handle = publish_font_resource(registry, static_cast<kstd::vector<uint8_t> &&>(resource),
                                            validation);
  REQUIRE(handle);
  const auto face = registry.acquire(*handle);
  REQUIRE(face);
  REQUIRE(face->glyphFor('A') == 0);
  REQUIRE(face->hasGlyphFor('A'));
  REQUIRE(face->glyphFor('Z') == 2);
  REQUIRE_FALSE(face->hasGlyphFor('Z'));

  TextRun run;
  auto realization = Realization::create(face, 12, HintPolicy::Hinted);
  REQUIRE(realization);
  REQUIRE(layout_text(**realization, "AZ", 2, run) == kstd::error_code{});
  REQUIRE(run.glyphIds.size() == 2);
  REQUIRE(run.glyphIds[0] == 0);
  REQUIRE(run.glyphIds[1] == 2);
  REQUIRE(run.glyphs[0]->top == 5);
  REQUIRE(run.glyphs[1]->top == -1);
  REQUIRE_FALSE(should_use_bitmap_fallback(*face, 'A', true));
  REQUIRE(should_use_bitmap_fallback(*face, 'Z', true));
  REQUIRE_FALSE(should_use_bitmap_fallback(*face, 'Z', false));

  DefaultFont defaults(registry);
  REQUIRE(defaults.publish(*handle, *handle, 12, true) == kstd::error_code{});
  auto snapshot = defaults.snapshot();
  auto mapped = snapshot.ascii->glyph(0, 'A');
  auto defaulted = snapshot.ascii->glyph(0, 'Z');
  REQUIRE(mapped);
  REQUIRE(defaulted);
  REQUIRE((*mapped)->width == 3);
  REQUIRE((*defaulted)->width == 5);
  REQUIRE((*mapped)->bits[0] != (*defaulted)->bits[0]);
  UiFontHandle uiFont = UiFontHandle::adopt(static_cast<UiFont &&>(snapshot));
  auto ui = kernel::user::UiText::of(static_cast<UiFontHandle &&>(uiFont));
  ui.prewarm("AZ", 2);
  REQUIRE(ui.width("A", 1, false) == 5);
  REQUIRE(ui.width("Z", 1, false) == 6);
  uint32_t painted = 0;
  ui.draw(4, 0, "AZ", 2, false, 1, 0, false,
          [&](int32_t left, int32_t top, int32_t right, int32_t bottom, uint32_t) {
            REQUIRE(left < right);
            REQUIRE(top < bottom);
            ++painted;
          });
  REQUIRE(painted > 0);
}

TEST_CASE("GFX DrawText syscall draws PCF glyph zero and bitmap-falls back for unmapped text",
          "[font][face][bitmap][gfx][syscall]") {
  pcf_fixture::Fixture fixture;
  auto &encoding = fixture.get(pcf_fixture::EncodingTable);
  pcf_fixture::write16(encoding, 12, 0x42, false);
  pcf_fixture::write16(encoding, 14, 0, false);
  pcf_fixture::write16(encoding, 16, 2, false);
  const auto file = fixture.build();
  loader::DecodeError decodeError{};
  auto resource = decode_to_kernel({file.data(), file.size()}, decodeError);
  REQUIRE(decodeError == loader::DecodeError::None);

  FaceRegistry registry;
  uint32_t validation = 0;
  const auto faceHandle = publish_font_resource(
      registry, static_cast<kstd::vector<uint8_t> &&>(resource), validation);
  REQUIRE(faceHandle);
  const auto face = registry.acquire(*faceHandle);
  REQUIRE(face);
  REQUIRE(face->glyphFor('A') == 0);
  REQUIRE(face->hasGlyphFor('A'));
  REQUIRE(face->glyphFor('Z') == 2);
  REQUIRE_FALSE(face->hasGlyphFor('Z'));

  DefaultFont defaults(registry);
  REQUIRE(defaults.publish(*faceHandle, *faceHandle, 12, true) == kstd::error_code{});

  EnsureObjectManagerInitialized();
  auto createdProcess = kernel::CreateKObject<kernel::KProcessObject>(
      kstd::static_string<64>("pcf-gfx-draw-process"));
  REQUIRE(createdProcess);
  auto process = *createdProcess;
  process->pid = 97;
  process->incarnation = 1;
  process->address_space.owner_pid = process->pid;
  process->address_space.current_base = kernel::VirtualAddress{0x10000000};
  process->address_space.limit = kernel::VirtualAddress{0x20000000};
  process->address_space.translation_root = HAL_VMM_GetCurrentTranslationRoot();
  auto createdThread = kernel::CreateKObject<kernel::KThreadObject>(
      kstd::static_string<64>("pcf-gfx-draw-thread"));
  REQUIRE(createdThread);
  auto thread = *createdThread;
  thread->owner_process = process.get();
  test_sched::SetCurrentThread(thread);
  struct ResetCurrentThread {
    ~ResetCurrentThread() { test_sched::SetCurrentThread(nullptr); }
  } resetThread;
  struct DrawCleanup {
    kernel::KProcessObject &process;
    uint32_t dc{}, bitmap{}, font{};
    ~DrawCleanup() {
      if (dc) {
        __KRN_GFX_DELETEDC_V1 args{};
        args.dc = dc;
        (void) handle_DeleteDC_V1(static_cast<__KRN_GFX_DELETEDC_V1 &&>(args));
      }
      if (bitmap) {
        __KRN_GFX_DELETEOBJECT_V1 args{};
        args.object = bitmap;
        (void) handle_DeleteObject_V1(static_cast<__KRN_GFX_DELETEOBJECT_V1 &&>(args));
      }
      if (font) (void) process.handles.Close(static_cast<kernel::KHandle>(font));
    }
  } cleanup{*process};

  __KRN_GFX_CREATEDC_V1 createDc{};
  createDc.initFlags = DCInitFlags_Memory;
  REQUIRE(handle_CreateDC_V1(static_cast<__KRN_GFX_CREATEDC_V1 &&>(createDc)) ==
          kstd::error_code{});
  cleanup.dc = createDc.handle;

  __KRN_GFX_CREATEBITMAP_V1 createBitmap{};
  createBitmap.width = 64;
  createBitmap.height = 32;
  createBitmap.format = PixelFormat_INDEX8;
  REQUIRE(handle_CreateBitmap_V1(
              static_cast<__KRN_GFX_CREATEBITMAP_V1 &&>(createBitmap)) ==
          kstd::error_code{});
  cleanup.bitmap = createBitmap.handle;
  const auto bitmapEntry = process->handles.Lookup(
      static_cast<kernel::KHandle>(createBitmap.handle));
  REQUIRE(bitmapEntry);
  const auto surface = bitmapEntry->object.As<kernel::KSurface>();
  REQUIRE(surface);

  auto createdFont = kernel::CreateAnonymousKObject<kernel::font::FontObject>();
  REQUIRE(createdFont);
  auto font = *createdFont;
  font->snapshot = defaults.snapshot();
  font->generation = font->snapshot.generation;
  font->fallback = GlyphFallbackPolicy_FallbackBitmapForUnmapped;
  font->bitmap = false;
  const auto fontHandle = process->handles.Allocate(
      kernel::KObjectPtr<kernel::KObject>(font.get()),
      kernel::ProcessHandleTable::HandleAccess::Read |
          kernel::ProcessHandleTable::HandleAccess::Write,
      kernel::ProcessHandleTable::HandleFlags::None);
  REQUIRE(fontHandle);
  cleanup.font = static_cast<uint32_t>(*fontHandle);

  __KRN_GFX_SELECTOBJECT_V1 selectBitmap{};
  selectBitmap.dc = createDc.handle;
  selectBitmap.object = createBitmap.handle;
  REQUIRE(handle_SelectObject_V1(
              static_cast<__KRN_GFX_SELECTOBJECT_V1 &&>(selectBitmap)) ==
          kstd::error_code{});
  __KRN_GFX_SELECTFONT_V1 selectFont{};
  selectFont.dc = createDc.handle;
  selectFont.font = cleanup.font;
  REQUIRE(handle_SelectFont_V1(
              static_cast<__KRN_GFX_SELECTFONT_V1 &&>(selectFont)) ==
          kstd::error_code{});
  __KRN_GFX_SETDRAWCOLORS_V1 colors{};
  colors.dc = createDc.handle;
  colors.foreground = 0x00800000u; // COLORREF RGB(0, 0, 128): palette16 index 1
  colors.background = 0;
  REQUIRE(handle_SetDrawColors_V1(
              static_cast<__KRN_GFX_SETDRAWCOLORS_V1 &&>(colors)) ==
          kstd::error_code{});
  __KRN_GFX_SETDRAWCOLORS_V1 invalidColors{};
  invalidColors.dc = createDc.handle;
  invalidColors.foreground = 0x01000000u; // COLORREF reserved bits
  invalidColors.background = 0;
  REQUIRE(handle_SetDrawColors_V1(
              static_cast<__KRN_GFX_SETDRAWCOLORS_V1 &&>(invalidColors)) ==
          kernel::KernelError::InvalidArgument);

  __KRN_GFX_GETFONTMETRICS_V1 defaultMetrics{};
  defaultMetrics.font = cleanup.font;
  REQUIRE(handle_GetFontMetrics_V1(
              static_cast<__KRN_GFX_GETFONTMETRICS_V1 &&>(defaultMetrics)) ==
          kstd::error_code{});
  REQUIRE(defaultMetrics.metrics.cellWidth ==
          font->snapshot.ascii->summaries[0][0][1].cellWidth);

  __KRN_GFX_SETFONTTEXTFORMAT_V1 setFormat{};
  setFormat.font = cleanup.font;
  setFormat.format = {
      .style = TextStyle_StyleBold,
      .layout = TextLayoutMode_LayoutUniformGrid,
      .repertoire = TextRepertoire_RepertoireTerminal};
  REQUIRE(handle_SetFontTextFormat_V1(
              static_cast<__KRN_GFX_SETFONTTEXTFORMAT_V1 &&>(setFormat)) ==
          kstd::error_code{});
  __KRN_GFX_GETFONTMETRICS_V1 boldTerminalMetrics{};
  boldTerminalMetrics.font = cleanup.font;
  REQUIRE(handle_GetFontMetrics_V1(static_cast<
              __KRN_GFX_GETFONTMETRICS_V1 &&>(boldTerminalMetrics)) ==
          kstd::error_code{});
  REQUIRE(boldTerminalMetrics.metrics.cellWidth ==
          font->snapshot.ascii->summaries[1][1][1].cellWidth);
  REQUIRE(boldTerminalMetrics.metrics.lineHeight ==
          font->snapshot.ascii->summaries[1][1][1].lineHeight);

  __KRN_GFX_MEASURETEXT_V1 measure{};
  measure.font = cleanup.font;
  measure.text = {"AZ", 2};
  REQUIRE(handle_MeasureText_V1(
              static_cast<__KRN_GFX_MEASURETEXT_V1 &&>(measure)) ==
          kstd::error_code{});
  REQUIRE(measure.extent.advanceWidth ==
          2 * boldTerminalMetrics.metrics.cellWidth);
  REQUIRE(measure.extent.lineHeight >= boldTerminalMetrics.metrics.lineHeight);

  setFormat.format.style = TextStyle_StyleRegular;
  REQUIRE(handle_SetFontTextFormat_V1(
              static_cast<__KRN_GFX_SETFONTTEXTFORMAT_V1 &&>(setFormat)) ==
          kstd::error_code{});
  __KRN_GFX_GETFONTMETRICS_V1 terminalMetrics{};
  terminalMetrics.font = cleanup.font;
  REQUIRE(handle_GetFontMetrics_V1(static_cast<
              __KRN_GFX_GETFONTMETRICS_V1 &&>(terminalMetrics)) ==
          kstd::error_code{});
  REQUIRE(terminalMetrics.metrics.cellWidth ==
          font->snapshot.ascii->summaries[0][1][1].cellWidth);
  measure.text = {"AZ", 2};
  REQUIRE(handle_MeasureText_V1(
              static_cast<__KRN_GFX_MEASURETEXT_V1 &&>(measure)) ==
          kstd::error_code{});
  REQUIRE(measure.extent.advanceWidth ==
          2 * terminalMetrics.metrics.cellWidth);

  setFormat.format.repertoire = TextRepertoire_RepertoireBasic;
  REQUIRE(handle_SetFontTextFormat_V1(
              static_cast<__KRN_GFX_SETFONTTEXTFORMAT_V1 &&>(setFormat)) ==
          kstd::error_code{});
  measure.text = {"\xef\xbf\xbd", 3};
  REQUIRE(handle_MeasureText_V1(
              static_cast<__KRN_GFX_MEASURETEXT_V1 &&>(measure)) ==
          kstd::error_code{});
  setFormat.format.repertoire = TextRepertoire_RepertoireTerminal;
  REQUIRE(handle_SetFontTextFormat_V1(
              static_cast<__KRN_GFX_SETFONTTEXTFORMAT_V1 &&>(setFormat)) ==
          kstd::error_code{});

  setFormat.format.style = static_cast<TextStyle>(UINT32_MAX);
  REQUIRE(handle_SetFontTextFormat_V1(
              static_cast<__KRN_GFX_SETFONTTEXTFORMAT_V1 &&>(setFormat)) ==
          kernel::KernelError::InvalidArgument);
  setFormat.format.style = TextStyle_StyleRegular;
  __KRN_GFX_GETFONTMETRICS_V1 unchangedMetrics{};
  unchangedMetrics.font = cleanup.font;
  REQUIRE(handle_GetFontMetrics_V1(static_cast<
              __KRN_GFX_GETFONTMETRICS_V1 &&>(unchangedMetrics)) ==
          kstd::error_code{});
  REQUIRE(unchangedMetrics.metrics.cellWidth ==
          terminalMetrics.metrics.cellWidth);

  __KRN_GFX_DRAWTEXT_V1 draw{};
  draw.dc = createDc.handle;
  draw.x = 2;
  draw.y = 1;
  draw.text = {"AZ", 2};
  REQUIRE(handle_DrawText_V1(static_cast<__KRN_GFX_DRAWTEXT_V1 &&>(draw)) ==
          kstd::error_code{});

  const auto *pixels = surface->backing->directAddress.as_ptr<const uint8_t>();
  REQUIRE(pixels);
  const auto mapped = face->bitmapView().glyph(0);
  const int64_t baseline = terminalMetrics.metrics.baselineOffset;
  const int64_t mappedLeft = draw.x + mapped.left;
  const int64_t mappedTop = draw.y + baseline - mapped.top;
  for (uint32_t row = 0; row < mapped.height; ++row)
    for (uint32_t column = 0; column < mapped.width; ++column) {
      const bool set = mapped.mask.data[row * mapped.stride + column / 8] &
                       (0x80u >> (column & 7));
      const int64_t x = mappedLeft + column;
      const int64_t y = mappedTop + row;
      REQUIRE(x >= 0);
      REQUIRE(y >= 0);
      REQUIRE(x < surface->width);
      REQUIRE(y < surface->height);
      const size_t at = static_cast<size_t>(y) * surface->width +
                        static_cast<size_t>(x);
      REQUIRE((pixels[at] == 1) == set);
    }

  auto fallback = builtin_bitmap_glyph('Z');
  REQUIRE(fallback);
  const int64_t fallbackLeft =
      static_cast<int64_t>(draw.x) + terminalMetrics.metrics.cellWidth;
  const int64_t fallbackTop = draw.y + baseline - (*fallback)->top;
  for (uint32_t row = 0; row < (*fallback)->height; ++row)
    for (uint32_t column = 0; column < (*fallback)->width; ++column) {
      const bool set = (*fallback)->bits[row * (*fallback)->stride + column / 8] &
                       (0x80u >> (column & 7));
      const int64_t x = fallbackLeft + column;
      const int64_t y = fallbackTop + row;
      REQUIRE(x >= 0);
      REQUIRE(y >= 0);
      REQUIRE(x < surface->width);
      REQUIRE(y < surface->height);
      const size_t at = static_cast<size_t>(y) * surface->width +
                        static_cast<size_t>(x);
      REQUIRE((pixels[at] == 1) == set);
    }

  __KRN_GFX_DELETEDC_V1 deleteBitmapDc{};
  deleteBitmapDc.dc = cleanup.dc;
  REQUIRE(handle_DeleteDC_V1(
              static_cast<__KRN_GFX_DELETEDC_V1 &&>(deleteBitmapDc)) ==
          kstd::error_code{});
  cleanup.dc = 0;
  __KRN_GFX_DELETEOBJECT_V1 deleteBitmap{};
  deleteBitmap.object = cleanup.bitmap;
  REQUIRE(handle_DeleteObject_V1(
              static_cast<__KRN_GFX_DELETEOBJECT_V1 &&>(deleteBitmap)) ==
          kstd::error_code{});
  cleanup.bitmap = 0;

  std::array<uint32_t, 256> dibPalette{};
  dibPalette[37] = 0xff0000a0;
  __KRN_GFX_CREATEDIBSECTION_V1 createDib{};
  createDib.width = 64;
  createDib.height = 32;
  createDib.topDown = 1;
  createDib.palette =
      kernel::borrowed_ptr<uint32_t>(dibPalette.data(), dibPalette.size());
  createDib.palette_len = dibPalette.size();
  REQUIRE(handle_CreateDIBSection_V1(
              static_cast<__KRN_GFX_CREATEDIBSECTION_V1 &&>(createDib)) ==
          kstd::error_code{});
  cleanup.bitmap = createDib.handle;
  const auto dibEntry = process->handles.Lookup(
      static_cast<kernel::KHandle>(createDib.handle));
  REQUIRE(dibEntry);
  const auto dibSurface = dibEntry->object.As<kernel::KSurface>();
  REQUIRE(dibSurface);
  REQUIRE(dibSurface->palette.rgb[37] == 0x0000a0);

  __KRN_GFX_CREATEDC_V1 createDibDc{};
  createDibDc.initFlags = DCInitFlags_Memory;
  REQUIRE(handle_CreateDC_V1(
              static_cast<__KRN_GFX_CREATEDC_V1 &&>(createDibDc)) ==
          kstd::error_code{});
  cleanup.dc = createDibDc.handle;
  __KRN_GFX_SELECTOBJECT_V1 selectDib{};
  selectDib.dc = createDibDc.handle;
  selectDib.object = createDib.handle;
  REQUIRE(handle_SelectObject_V1(
              static_cast<__KRN_GFX_SELECTOBJECT_V1 &&>(selectDib)) ==
          kstd::error_code{});
  __KRN_GFX_SELECTFONT_V1 selectDibFont{};
  selectDibFont.dc = createDibDc.handle;
  selectDibFont.font = cleanup.font;
  REQUIRE(handle_SelectFont_V1(
              static_cast<__KRN_GFX_SELECTFONT_V1 &&>(selectDibFont)) ==
          kstd::error_code{});
  colors.dc = createDibDc.handle;
  colors.foreground = 0x00800000u; // RGB(0, 0, 128): nearest DIB entry is 37
  colors.background = 0;
  REQUIRE(handle_SetDrawColors_V1(
              static_cast<__KRN_GFX_SETDRAWCOLORS_V1 &&>(colors)) ==
          kstd::error_code{});

  __KRN_GFX_RECTANGLE_V1 rectangle{};
  rectangle.dc = createDibDc.handle;
  rectangle.left = 40;
  rectangle.top = 2;
  rectangle.right = 45;
  rectangle.bottom = 6;
  REQUIRE(handle_Rectangle_V1(
              static_cast<__KRN_GFX_RECTANGLE_V1 &&>(rectangle)) ==
          kstd::error_code{});

  __KRN_GFX_MOVETO_V1 move{};
  move.dc = createDibDc.handle;
  move.x = 45;
  move.y = 10;
  REQUIRE(handle_MoveTo_V1(static_cast<__KRN_GFX_MOVETO_V1 &&>(move)) ==
          kstd::error_code{});
  __KRN_GFX_LINETO_V1 line{};
  line.dc = createDibDc.handle;
  line.x = 52;
  line.y = 10;
  REQUIRE(handle_LineTo_V1(static_cast<__KRN_GFX_LINETO_V1 &&>(line)) ==
          kstd::error_code{});

  draw.dc = createDibDc.handle;
  REQUIRE(handle_DrawText_V1(
              static_cast<__KRN_GFX_DRAWTEXT_V1 &&>(draw)) ==
          kstd::error_code{});
  const auto *dibPixels =
      dibSurface->backing->directAddress.as_ptr<const uint8_t>();
  REQUIRE(dibPixels);
  REQUIRE(dibPixels[2 * dibSurface->width + 40] == 37);
  REQUIRE(dibPixels[10 * dibSurface->width + 48] == 37);
  bool sawDibTextForeground = false;
  for (uint32_t row = 0; row < mapped.height && !sawDibTextForeground; ++row)
    for (uint32_t column = 0; column < mapped.width; ++column) {
      const bool set = mapped.mask.data[row * mapped.stride + column / 8] &
                       (0x80u >> (column & 7));
      if (!set) continue;
      const int64_t x = mappedLeft + static_cast<int64_t>(column);
      const int64_t y = mappedTop + static_cast<int64_t>(row);
      REQUIRE(x >= 0);
      REQUIRE(y >= 0);
      REQUIRE(x < dibSurface->width);
      REQUIRE(y < dibSurface->height);
      REQUIRE(dibPixels[static_cast<size_t>(y) * dibSurface->width +
                        static_cast<size_t>(x)] == 37);
      sawDibTextForeground = true;
      break;
    }
  REQUIRE(sawDibTextForeground);
}

TEST_CASE("DIB syscalls present a synthetic frame from indexed RAM and release both views",
          "[gfx][dib][syscall]") {
  EnsureObjectManagerInitialized();
  auto createdProcess = kernel::CreateKObject<kernel::KProcessObject>(
      kstd::static_string<64>("dib-mapping-process"));
  REQUIRE(createdProcess);
  auto process = *createdProcess;
  process->pid = 97;
  process->incarnation = 9;
  process->address_space.owner_pid = process->pid;
  process->address_space.current_base = kernel::VirtualAddress{0x10000000};
  process->address_space.limit = kernel::VirtualAddress{0x20000000};
  process->address_space.translation_root = HAL_VMM_GetCurrentTranslationRoot();

  auto createdThread = kernel::CreateKObject<kernel::KThreadObject>(
      kstd::static_string<64>("dib-mapping-thread"));
  REQUIRE(createdThread);
  auto thread = *createdThread;
  thread->owner_process = process.get();
  test_sched::SetCurrentThread(thread);
  struct ResetCurrentThread {
    ~ResetCurrentThread() { test_sched::SetCurrentThread(nullptr); }
  } resetThread;
  struct DibCleanup {
    kernel::KProcessObject &process;
    uint32_t dc{};
    uint32_t dib{};
    kernel::HDC windowDC{};
    ~DibCleanup() {
      if (windowDC) {
        kernel::gfx::DetachWindowDC(&process, windowDC);
        (void)kernel::gfx::CloseDC(&process, windowDC);
      }
      if (dc) {
        __KRN_GFX_DELETEDC_V1 args{};
        args.dc = dc;
        (void)handle_DeleteDC_V1(static_cast<__KRN_GFX_DELETEDC_V1 &&>(args));
      }
      if (dib) {
        __KRN_GFX_DELETEOBJECT_V1 args{};
        args.object = dib;
        (void)handle_DeleteObject_V1(static_cast<__KRN_GFX_DELETEOBJECT_V1 &&>(args));
      }
    }
  } cleanup{*process};

  std::array<uint32_t, 256> palette{};
  palette[37] = 0xff9b472d;
  __KRN_GFX_CREATEDIBSECTION_V1 create{};
  create.width = 3;
  create.height = 2;
  create.topDown = 0;
  create.palette = kernel::borrowed_ptr<uint32_t>(palette.data(), palette.size());
  create.palette_len = palette.size();
  REQUIRE(handle_CreateDIBSection_V1(
              static_cast<__KRN_GFX_CREATEDIBSECTION_V1 &&>(create)) ==
          kstd::error_code{});
  cleanup.dib = create.handle;
  const kernel::VirtualAddress userMapping{create.bits};
  kernel::VirtualAddress kernelMapping{};
  {
    const auto entry = process->handles.Lookup(
        static_cast<kernel::KHandle>(create.handle));
    REQUIRE(entry);
    const auto surface = entry->object.As<kernel::KSurface>();
    REQUIRE(surface);
    REQUIRE(surface->dibSection);
    REQUIRE(surface->type == kernel::SurfaceType::OffscreenBitmap);
    REQUIRE(surface->adapter == nullptr);
    REQUIRE(surface->pixelFormat == kernel::PixelFormat::INDEX8);
    REQUIRE(surface->bpp == 8);
    REQUIRE(surface->pitch == -4);
    REQUIRE(surface->sizeInBytes == 8);
    REQUIRE(surface->palette.rgb[37] == 0x009b472d);
    REQUIRE(surface->userMapping == userMapping);
    REQUIRE(surface->backing->kind == kernel::KMemoryBackingObject::Kind::Shared);
    REQUIRE(surface->backing->directAddress);
    kernelMapping = surface->backing->directAddress;
    const auto *userVad = process->address_space.vads.find(userMapping);
    const auto *kernelVad =
        KE_VMM_GetKernelAddressSpace().vads.find(kernelMapping);
    REQUIRE(userVad);
    REQUIRE(kernelVad);
    REQUIRE(userVad->backing == surface->backing);
    REQUIRE(kernelVad->backing == surface->backing);
    REQUIRE(kernel::vmm::has_flag(userVad->flags, kernel::vmm::ProtectFlags::USER));
    REQUIRE(kernel::vmm::has_flag(userVad->flags, kernel::vmm::ProtectFlags::WRITE));
  }

  __KRN_GFX_CREATEDIBSECTION_V1 invalid{};
  invalid.width = 4096;
  invalid.height = 4097;
  invalid.topDown = 1;
  invalid.palette = kernel::borrowed_ptr<uint32_t>(palette.data(), palette.size());
  invalid.palette_len = palette.size();
  REQUIRE(handle_CreateDIBSection_V1(
              static_cast<__KRN_GFX_CREATEDIBSECTION_V1 &&>(invalid)) ==
          kernel::KernelError::InvalidArgument);

  __KRN_GFX_CREATEDC_V1 createDc{};
  createDc.initFlags = DCInitFlags_Memory;
  REQUIRE(handle_CreateDC_V1(static_cast<__KRN_GFX_CREATEDC_V1 &&>(createDc)) ==
          kstd::error_code{});
  cleanup.dc = createDc.handle;
  __KRN_GFX_SELECTOBJECT_V1 select{};
  select.dc = createDc.handle;
  select.object = create.handle;
  REQUIRE(handle_SelectObject_V1(
              static_cast<__KRN_GFX_SELECTOBJECT_V1 &&>(select)) ==
          kstd::error_code{});
  std::array<uint32_t, 2> updates{0xff123456, 0x80abcdef};
  __KRN_GFX_SETDIBCOLORTABLE_V1 setColors{};
  setColors.dc = createDc.handle;
  setColors.start = 250;
  setColors.colors = kernel::borrowed_ptr<uint32_t>(updates.data(), updates.size());
  setColors.colors_len = updates.size();
  REQUIRE(handle_SetDIBColorTable_V1(
              static_cast<__KRN_GFX_SETDIBCOLORTABLE_V1 &&>(setColors)) ==
          kstd::error_code{});
  REQUIRE(setColors.written == 2);
  {
    const auto entry = process->handles.Lookup(
        static_cast<kernel::KHandle>(create.handle));
    REQUIRE(entry);
    const auto surface = entry->object.As<kernel::KSurface>();
    REQUIRE(surface->palette.rgb[250] == 0x00123456);
    REQUIRE(surface->palette.rgb[251] == 0x00abcdef);
  }
  setColors.start = 255;
  setColors.colors = kernel::borrowed_ptr<uint32_t>(updates.data(), 1);
  setColors.colors_len = 1;
  REQUIRE(handle_SetDIBColorTable_V1(
              static_cast<__KRN_GFX_SETDIBCOLORTABLE_V1 &&>(setColors)) ==
          kstd::error_code{});
  {
    const auto entry = process->handles.Lookup(
        static_cast<kernel::KHandle>(create.handle));
    REQUIRE(entry);
    REQUIRE(entry->object.As<kernel::KSurface>()->palette.rgb[255] ==
            0x00123456);
  }
  setColors.colors =
      kernel::borrowed_ptr<uint32_t>(updates.data(), updates.size());
  setColors.colors_len = updates.size();
  setColors.start = 255;
  REQUIRE(handle_SetDIBColorTable_V1(
              static_cast<__KRN_GFX_SETDIBCOLORTABLE_V1 &&>(setColors)) ==
          kernel::KernelError::InvalidArgument);
  __KRN_GFX_DELETEOBJECT_V1 deleteSelected{};
  deleteSelected.object = create.handle;
  REQUIRE(handle_DeleteObject_V1(
              static_cast<__KRN_GFX_DELETEOBJECT_V1 &&>(deleteSelected)) ==
          kernel::KernelError::InvalidState);

  __KRN_GFX_DELETEDC_V1 deleteDc{};
  deleteDc.dc = cleanup.dc;
  REQUIRE(handle_DeleteDC_V1(static_cast<__KRN_GFX_DELETEDC_V1 &&>(deleteDc)) ==
          kstd::error_code{});
  cleanup.dc = 0;
  REQUIRE(handle_DeleteObject_V1(
              static_cast<__KRN_GFX_DELETEOBJECT_V1 &&>(deleteSelected)) ==
          kstd::error_code{});
  cleanup.dib = 0;
  REQUIRE(process->address_space.vads.find(userMapping) == nullptr);
  REQUIRE(KE_VMM_GetKernelAddressSpace().vads.find(kernelMapping) == nullptr);

  __KRN_GFX_CREATEDIBSECTION_V1 frame{};
  frame.width = 320;
  frame.height = 200;
  frame.topDown = 1;
  for (uint32_t i = 0; i < palette.size(); ++i)
    palette[i] = i * 0x00010101u;
  palette[37] = 0x009b472d;
  frame.palette = kernel::borrowed_ptr<uint32_t>(palette.data(), palette.size());
  frame.palette_len = palette.size();
  REQUIRE(handle_CreateDIBSection_V1(
              static_cast<__KRN_GFX_CREATEDIBSECTION_V1 &&>(frame)) ==
          kstd::error_code{});
  cleanup.dib = frame.handle;
  kernel::VirtualAddress frameUserMapping{frame.bits};
  kernel::VirtualAddress frameKernelMapping{};
  kernel::KObjectPtr<kernel::KSurface> frameSurface;
  {
    const auto entry = process->handles.Lookup(
        static_cast<kernel::KHandle>(frame.handle));
    REQUIRE(entry);
    const auto surface = entry->object.As<kernel::KSurface>();
    REQUIRE(surface);
    REQUIRE(surface->width == 320);
    REQUIRE(surface->height == 200);
    REQUIRE(surface->pitch == 320);
    REQUIRE(surface->sizeInBytes == 320u * 200u);
    REQUIRE(surface->backing->kind == kernel::KMemoryBackingObject::Kind::Shared);
    REQUIRE(surface->adapter == nullptr);
    REQUIRE(surface->backing->directAddress);
    frameKernelMapping = surface->backing->directAddress;
    frameSurface = surface;
    const auto *userVad = process->address_space.vads.find(frameUserMapping);
    const auto *kernelVad =
        KE_VMM_GetKernelAddressSpace().vads.find(frameKernelMapping);
    REQUIRE(userVad);
    REQUIRE(kernelVad);
    REQUIRE(userVad->backing == surface->backing);
    REQUIRE(kernelVad->backing == surface->backing);
  }

  auto *framePixels = frameKernelMapping.as_ptr<uint8_t>();
  for (uint32_t y = 0; y < 200; ++y)
    for (uint32_t x = 0; x < 320; ++x)
      framePixels[y * 320 + x] = static_cast<uint8_t>(x + 17 * y);
  framePixels[50 * 320 + 80] = 5;
  const auto *kernelPixels = frameKernelMapping.as_ptr<const uint8_t>();
  REQUIRE(kernelPixels[0] == 0);
  REQUIRE(kernelPixels[1] == 1);
  REQUIRE(kernelPixels[320] == 17);
  REQUIRE(kernelPixels[50 * 320 + 80] == 5);

  __KRN_GFX_CREATEDC_V1 sourceDc{};
  sourceDc.initFlags = DCInitFlags_Memory;
  REQUIRE(handle_CreateDC_V1(
              static_cast<__KRN_GFX_CREATEDC_V1 &&>(sourceDc)) ==
          kstd::error_code{});
  cleanup.dc = sourceDc.handle;
  __KRN_GFX_SELECTOBJECT_V1 selectFrame{};
  selectFrame.dc = sourceDc.handle;
  selectFrame.object = frame.handle;
  REQUIRE(handle_SelectObject_V1(
              static_cast<__KRN_GFX_SELECTOBJECT_V1 &&>(selectFrame)) ==
          kstd::error_code{});

  auto createdWindowSurface = kernel::CreateAnonymousKObject<kernel::KSurface>();
  auto createdWindowBacking =
      kernel::CreateAnonymousKObject<kernel::KMemoryBackingObject>();
  REQUIRE(createdWindowSurface);
  REQUIRE(createdWindowBacking);
  auto windowSurface = *createdWindowSurface;
  auto windowBacking = *createdWindowBacking;
  std::vector<uint8_t> windowPixels(640u * 480u * 4u, 0x5a);
  windowBacking->directAddress =
      kernel::VirtualAddress::from_ptr(windowPixels.data());
  windowBacking->size = windowPixels.size();
  windowSurface->backing = windowBacking;
  windowSurface->width = 640;
  windowSurface->height = 480;
  windowSurface->pitch = 640 * 4;
  windowSurface->bpp = 32;
  windowSurface->pixelFormat = kernel::PixelFormat::ARGB32;
  windowSurface->type = kernel::SurfaceType::Framebuffer;
  windowSurface->flags = kernel::SurfaceFlags::Linear;

  const auto createdWindowDc = kernel::gfx::CreateDC(process.get());
  REQUIRE(createdWindowDc);
  cleanup.windowDC = *createdWindowDc;
  kernel::KClipRect windowClip{10, 20, 630, 380};
  REQUIRE(kernel::gfx::BindWindowDC(
              process.get(), cleanup.windowDC,
              {.target = windowSurface.get(),
               .clipStorage = {&windowClip, 1},
               .clip = {&windowClip, 1},
               .hwnd = 1}) == kstd::error_code{});

  std::array<uint32_t, 2> replacementColors{0x00e15a19, 0x004eb7d3};
  __KRN_GFX_SETDIBCOLORTABLE_V1 setFrameColors{};
  setFrameColors.dc = sourceDc.handle;
  setFrameColors.start = 5;
  setFrameColors.colors =
      kernel::borrowed_ptr<uint32_t>(replacementColors.data(),
                                     replacementColors.size());
  setFrameColors.colors_len = replacementColors.size();
  REQUIRE(handle_SetDIBColorTable_V1(
              static_cast<__KRN_GFX_SETDIBCOLORTABLE_V1 &&>(setFrameColors)) ==
          kstd::error_code{});
  REQUIRE(setFrameColors.written == replacementColors.size());
  REQUIRE(frameSurface->palette.rgb[5] == replacementColors[0]);
  REQUIRE(frameSurface->palette.rgb[6] == replacementColors[1]);

  __KRN_GFX_STRETCHBLT_V1 stretch{};
  stretch.dstDC = cleanup.windowDC;
  stretch.dstWidth = 640;
  stretch.dstHeight = 400;
  stretch.srcDC = sourceDc.handle;
  stretch.srcWidth = 320;
  stretch.srcHeight = 200;
  stretch.mode = StretchBltMode_COLORONCOLOR;
  stretch.rop = RasterOp_SRCCOPY;
  REQUIRE(handle_StretchBlt_V1(
              static_cast<__KRN_GFX_STRETCHBLT_V1 &&>(stretch)) ==
          kstd::error_code{});
  const auto readWindowPixel = [&](uint32_t x, uint32_t y) {
    uint32_t pixel = 0;
    std::memcpy(&pixel,
                windowPixels.data() + (static_cast<size_t>(y) * 640 + x) * 4,
                sizeof(pixel));
    return pixel;
  };
  REQUIRE(readWindowPixel(10, 20) == 0xffafafafu);
  REQUIRE(readWindowPixel(160, 100) == 0xffe15a19u);
  REQUIRE(readWindowPixel(9, 20) == 0x5a5a5a5au);
  REQUIRE(readWindowPixel(10, 19) == 0x5a5a5a5au);
  REQUIRE(readWindowPixel(630, 20) == 0x5a5a5a5au);
  REQUIRE(readWindowPixel(10, 380) == 0x5a5a5a5au);

  std::fill(windowPixels.begin(), windowPixels.end(), 0x5a);
  windowClip = {11, 381, 169, 479};
  stretch.x = 10;
  stretch.y = 380;
  stretch.dstWidth = 160;
  stretch.dstHeight = 100;
  REQUIRE(handle_StretchBlt_V1(
              static_cast<__KRN_GFX_STRETCHBLT_V1 &&>(stretch)) ==
          kstd::error_code{});
  REQUIRE(readWindowPixel(11, 381) == 0xff242424u);
  REQUIRE(readWindowPixel(168, 478) == 0xff404040u);
  REQUIRE(readWindowPixel(10, 381) == 0x5a5a5a5au);
  REQUIRE(readWindowPixel(11, 380) == 0x5a5a5a5au);

  stretch.dstDC = UINT32_MAX;
  REQUIRE(handle_StretchBlt_V1(
              static_cast<__KRN_GFX_STRETCHBLT_V1 &&>(stretch)) ==
          kernel::KernelError::InvalidHandle);
  stretch.dstDC = cleanup.windowDC;
  stretch.srcDC = UINT32_MAX;
  REQUIRE(handle_StretchBlt_V1(
              static_cast<__KRN_GFX_STRETCHBLT_V1 &&>(stretch)) ==
          kernel::KernelError::InvalidHandle);
  stretch.srcDC = sourceDc.handle;
  stretch.srcX = 1;
  stretch.srcWidth = 320;
  REQUIRE(handle_StretchBlt_V1(
              static_cast<__KRN_GFX_STRETCHBLT_V1 &&>(stretch)) ==
          kernel::KernelError::InvalidArgument);

  kernel::gfx::DetachWindowDC(process.get(), cleanup.windowDC);
  REQUIRE(kernel::gfx::CloseDC(process.get(), cleanup.windowDC) ==
          kstd::error_code{});
  cleanup.windowDC = 0;
  __KRN_GFX_DELETEDC_V1 deleteSourceDc{};
  deleteSourceDc.dc = cleanup.dc;
  REQUIRE(handle_DeleteDC_V1(
              static_cast<__KRN_GFX_DELETEDC_V1 &&>(deleteSourceDc)) ==
          kstd::error_code{});
  cleanup.dc = 0;
  __KRN_GFX_DELETEOBJECT_V1 deleteFrame{};
  deleteFrame.object = frame.handle;
  REQUIRE(handle_DeleteObject_V1(
              static_cast<__KRN_GFX_DELETEOBJECT_V1 &&>(deleteFrame)) ==
          kstd::error_code{});
  cleanup.dib = 0;
  frameSurface = nullptr;
  REQUIRE(process->address_space.vads.find(frameUserMapping) == nullptr);
  REQUIRE(KE_VMM_GetKernelAddressSpace().vads.find(frameKernelMapping) ==
          nullptr);
}

TEST_CASE("hinted realizations render in forward and reverse order", "[font][face]") {
  FaceRegistry registry;
  uint32_t validation = 0;
  auto handle = publish_font_resource(registry, regular(), validation);
  REQUIRE(handle.has_value());
  auto face = registry.acquire(*handle);
  REQUIRE(face);

  auto first = Realization::create(face, 16, HintPolicy::Hinted);
  auto second = Realization::create(face, 16, HintPolicy::Hinted);
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());

  const uint32_t count = face->glyphCount();
  const uint32_t limit = count < 400 ? count : 400;
  uint32_t expectedRenders = 0;
  for (uint32_t pass = 0; pass < 2; ++pass) {
    for (uint32_t i = 0; i < limit; ++i) {
      const uint32_t id = pass ? limit - 1 - i : i;
      auto a = (*first)->glyph(id);
      auto b = (*second)->glyph(id);
      REQUIRE(a.has_value());
      REQUIRE(b.has_value());
      const auto &x = **a;
      const auto &y = **b;
      if (x.width && x.height) ++expectedRenders;
      REQUIRE((*first)->stats().renders == expectedRenders);
      REQUIRE((*second)->stats().renders == expectedRenders);
      REQUIRE(x.width == y.width);
      REQUIRE(x.height == y.height);
      REQUIRE(x.left == y.left);
      REQUIRE(x.top == y.top);
      REQUIRE(x.stride == y.stride);
      REQUIRE(x.advance == y.advance);
      REQUIRE(x.hinted == y.hinted);
      REQUIRE(x.fallbacks == y.fallbacks);
      REQUIRE(x.bits.size() == y.bits.size());
      for (size_t k = 0; k < x.bits.size(); ++k) REQUIRE(x.bits[k] == y.bits[k]);
    }
  }
  REQUIRE((*first)->stats().renders == expectedRenders);
  REQUIRE((*second)->stats().renders == expectedRenders);
}

TEST_CASE("font program runs once per face and cached sizes match fresh faces", "[font][face]") {
  for (const bool useBold : {false, true}) {
    FaceRegistry registry;
    uint32_t validation = 0;
    auto shared = registry.acquire(*publish_font_resource(registry, useBold ? bold() : regular(), validation));
    auto fresh = registry.acquire(*publish_font_resource(registry, useBold ? bold() : regular(), validation));
    REQUIRE(shared);
    REQUIRE(fresh);
    auto small = Realization::create(shared, 12, HintPolicy::Hinted);
    auto cached = Realization::create(shared, 20, HintPolicy::Hinted);
    auto reference = Realization::create(fresh, 20, HintPolicy::Hinted);
    REQUIRE(small);
    REQUIRE(cached);
    REQUIRE(reference);
    REQUIRE(shared->fontProgram().runs() == (shared->fontProgram().per_size() ? 2u : 1u));
    REQUIRE(fresh->fontProgram().runs() == 1);
    REQUIRE((*cached)->hinting() == (*reference)->hinting());
    const uint32_t count = shared->glyphCount();
    for (uint32_t id = 0; id < (count < 300 ? count : 300); ++id) {
      auto a = (*cached)->glyph(id);
      auto b = (*reference)->glyph(id);
      REQUIRE(a.has_value());
      REQUIRE(b.has_value());
      REQUIRE((*a)->width == (*b)->width);
      REQUIRE((*a)->height == (*b)->height);
      REQUIRE((*a)->left == (*b)->left);
      REQUIRE((*a)->top == (*b)->top);
      REQUIRE((*a)->advance == (*b)->advance);
      REQUIRE((*a)->hinted == (*b)->hinted);
      REQUIRE((*a)->bits.size() == (*b)->bits.size());
      for (size_t k = 0; k < (*a)->bits.size(); ++k) REQUIRE((*a)->bits[k] == (*b)->bits[k]);
    }
  }
}

TEST_CASE("unhinted realizations rerender and returned masks stay alive", "[font][face]") {
  FaceRegistry registry;
  uint32_t validation = 0;
  auto handle = publish_font_resource(registry, regular(), validation);
  REQUIRE(handle.has_value());
  auto face = registry.acquire(*handle);
  auto realization = Realization::create(face, 16, HintPolicy::Unhinted);
  REQUIRE(realization.has_value());

  auto first = (*realization)->glyph(40);
  REQUIRE(first.has_value());
  const int32_t left = (*first)->left;
  const int32_t top = (*first)->top;
  const uint32_t width = (*first)->width;
  const uint32_t height = (*first)->height;
  const uint32_t stride = (*first)->stride;
  const int32_t advance = (*first)->advance;
  const auto bits = (*first)->bits;
  REQUIRE((*realization)->stats().renders == 1);

  auto second = (*realization)->glyph(40);
  REQUIRE(second.has_value());
  REQUIRE(second->get() != first->get());
  REQUIRE((*realization)->stats().renders == 2);
  REQUIRE((*first)->left == left);
  REQUIRE((*first)->top == top);
  REQUIRE((*first)->width == width);
  REQUIRE((*first)->height == height);
  REQUIRE((*first)->stride == stride);
  REQUIRE((*first)->advance == advance);
  REQUIRE((*first)->bits.size() == bits.size());
  for (size_t i = 0; i < bits.size(); ++i) REQUIRE((*first)->bits[i] == bits[i]);
}

TEST_CASE("default font publication is atomic", "[font][face]") {
  FaceRegistry registry;
  DefaultFont defaults(registry);
  uint32_t validation = 0;
  auto r = publish_font_resource(registry, regular(), validation);
  auto b = publish_font_resource(registry, bold(), validation);
  REQUIRE(r.has_value());
  REQUIRE(b.has_value());

  REQUIRE_FALSE(defaults.snapshot());
  REQUIRE(defaults.publish(*r, *b, 0) != kstd::error_code{});
  REQUIRE(defaults.publish(0xffffffffu, *b, 16) != kstd::error_code{});
  REQUIRE_FALSE(defaults.snapshot());

  REQUIRE(defaults.publish(*r, *b, 16) == kstd::error_code{});
  auto first = defaults.snapshot();
  REQUIRE(first);
  REQUIRE(first.generation == 1);

  REQUIRE(defaults.publish(*r, *b, 0) != kstd::error_code{});
  REQUIRE(defaults.publish(*r, 0xffffffffu, 16) != kstd::error_code{});
  REQUIRE(defaults.snapshot().generation == 1);
  REQUIRE(defaults.publish(*b, *r, 12) == kstd::error_code{});
  REQUIRE(defaults.snapshot().generation == 2);
  REQUIRE(defaults.snapshot().ppem == 12);
  REQUIRE(first.ppem == 16);

  REQUIRE(registry.close(*r) == kstd::error_code{});
  REQUIRE(registry.close(*b) == kstd::error_code{});
  auto kept = defaults.snapshot();
  REQUIRE(kept);
  REQUIRE(kept.regular->glyph(40).has_value());
}

TEST_CASE("default metrics match the legacy raster-mask summaries", "[font][face]") {
  FaceRegistry registry;
  DefaultFont defaults(registry);
  uint32_t validation = 0;
  const auto regularFace = publish_font_resource(registry, regular(), validation);
  const auto boldFace = publish_font_resource(registry, bold(), validation);
  REQUIRE(regularFace);
  REQUIRE(boldFace);
  REQUIRE(defaults.publish(*regularFace, *boldFace, 15) == kstd::error_code{});
  const UiFont font = defaults.snapshot();
  const Ref<Face> faces[2] = {registry.acquire(*regularFace), registry.acquire(*boldFace)};

  for (uint32_t style = 0; style < 2; ++style) {
    auto reference = Realization::create(faces[style], 15, HintPolicy::Hinted);
    REQUIRE(reference);
    Ref<GlyphMask> masks[UiGlyphs::Count]{};
    for (uint32_t i = 0; i < UiGlyphs::Count; ++i) {
      auto mask = (*reference)->glyph(font.ascii->glyphIds[style][i]);
      REQUIRE(mask);
      masks[i] = *mask;
      const GlyphMeasurement &measured = font.ascii->measurements[style][i];
      REQUIRE(measured.left == masks[i]->left);
      REQUIRE(measured.top == masks[i]->top);
      REQUIRE(measured.width == masks[i]->width);
      REQUIRE(measured.height == masks[i]->height);
      REQUIRE(measured.advance == masks[i]->advance);
    }
    auto replacement = (*reference)->glyph(font.ascii->replacementGlyphIds[style]);
    REQUIRE(replacement);
    const GlyphMeasurement &replacementMeasurement = font.ascii->replacementMeasurements[style];
    REQUIRE(replacementMeasurement.left == (*replacement)->left);
    REQUIRE(replacementMeasurement.top == (*replacement)->top);
    REQUIRE(replacementMeasurement.width == (*replacement)->width);
    REQUIRE(replacementMeasurement.height == (*replacement)->height);
    REQUIRE(replacementMeasurement.advance == (*replacement)->advance);

    for (uint32_t repertoire = 0; repertoire < 2; ++repertoire) {
      for (uint32_t fallback = 0; fallback < 2; ++fallback) {
        FontMetricsSummary expected{};
        expected.ascent = font.ascii->ascent[style];
        expected.descent = font.ascii->descent[style];
        expected.lineGap = font.ascii->lineGap[style];
        int64_t above = expected.ascent, below = expected.descent;
        int64_t left = INT64_MAX, right = INT64_MIN;
        int64_t top = INT64_MAX, bottom = INT64_MIN;
        uint32_t cellWidth = 0;
        auto include = [&](uint32_t codepoint, const GlyphMask &mask) {
          const bool bitmap = fallback && codepoint >= 0x20 && codepoint != 0x7f &&
                              faces[style]->glyphFor(codepoint) == 0;
          if (bitmap) {
            constexpr int64_t glyphTop = kernel::gfx::kFontAscent;
            constexpr int64_t glyphHeight = kernel::gfx::kFontAscent;
            const int64_t glyphBelow = glyphHeight - glyphTop;
            if (glyphTop > above) above = glyphTop;
            if (glyphBelow > below) below = glyphBelow;
            if (kernel::gfx::kFontCellWidth > cellWidth)
              cellWidth = kernel::gfx::kFontCellWidth;
            for (uint32_t row = 0; row < 7; ++row) {
              const uint8_t bits = kernel::gfx::BitmapGlyphRow(
                  static_cast<uint8_t>(kernel::gfx::kFontDefaultChar), row);
              for (uint32_t column = 0; column < 5; ++column) {
                if (!(bits & (16u >> column))) continue;
                const int64_t glyphLeft = column + 1;
                const int64_t glyphTopInCell = row * 2;
                if (glyphLeft < left) left = glyphLeft;
                if (glyphLeft + 1 > right) right = glyphLeft + 1;
                if (glyphTopInCell < top) top = glyphTopInCell;
                if (glyphTopInCell + 2 > bottom) bottom = glyphTopInCell + 2;
              }
            }
            return;
          }
          const int64_t glyphBelow = static_cast<int64_t>(mask.height) - mask.top;
          if (mask.top > above) above = mask.top;
          if (glyphBelow > below) below = glyphBelow;
          const int64_t inkRight = static_cast<int64_t>(mask.left) + mask.width;
          const int64_t candidateLeft = mask.left < 0 ? mask.left : 0;
          const int64_t candidateRight = inkRight > mask.advance ? inkRight : mask.advance;
          const int64_t candidateWidth = candidateRight - candidateLeft;
          if (candidateWidth > cellWidth) cellWidth = static_cast<uint32_t>(candidateWidth);
          const int64_t inkTop = -static_cast<int64_t>(mask.top);
          const int64_t inkBottom = inkTop + mask.height;
          if (mask.width && mask.height) {
            if (mask.left < left) left = mask.left;
            if (inkRight > right) right = inkRight;
          }
          if (inkTop < top) top = inkTop;
          if (inkBottom > bottom) bottom = inkBottom;
        };
        for (uint32_t i = 0; i < UiGlyphs::Count; ++i)
          include(UiGlyphs::FirstCodepoint + i, *masks[i]);
        if (repertoire) include(0xfffd, **replacement);
        if (left == INT64_MAX) left = right = top = bottom = 0;
        const uint64_t metricHeight = static_cast<uint64_t>(expected.ascent) +
                                      expected.descent + expected.lineGap;
        const uint64_t safeHeight = static_cast<uint64_t>(above + below);
        const uint64_t height = metricHeight > safeHeight ? metricHeight : safeHeight;
        expected.lineHeight = static_cast<uint32_t>(height);
        expected.baselineOffset = static_cast<uint32_t>(above);
        expected.cellWidth = cellWidth;
        expected.cellHeight = static_cast<uint32_t>(height);
        expected.inkLeft = static_cast<int32_t>(left);
        expected.inkTop = static_cast<int32_t>(top);
        expected.inkRight = static_cast<int32_t>(right);
        expected.inkBottom = static_cast<int32_t>(bottom);

        const FontMetricsSummary &actual = font.ascii->summaries[style][repertoire][fallback];
        REQUIRE(actual.ascent == expected.ascent);
        REQUIRE(actual.descent == expected.descent);
        REQUIRE(actual.lineGap == expected.lineGap);
        REQUIRE(actual.lineHeight == expected.lineHeight);
        REQUIRE(actual.baselineOffset == expected.baselineOffset);
        REQUIRE(actual.cellWidth == expected.cellWidth);
        REQUIRE(actual.cellHeight == expected.cellHeight);
        REQUIRE(actual.inkLeft == expected.inkLeft);
        REQUIRE(actual.inkTop == expected.inkTop);
        REQUIRE(actual.inkRight == expected.inkRight);
        REQUIRE(actual.inkBottom == expected.inkBottom);
      }
    }
  }
}

TEST_CASE("default publication measures lazily and text runs reuse glyph IDs", "[font][face]") {
  FaceRegistry registry;
  DefaultFont defaults(registry);
  uint32_t validation = 0;
  const auto regularFace = publish_font_resource(registry, regular(), validation);
  const auto boldFace = publish_font_resource(registry, bold(), validation);
  REQUIRE(regularFace);
  REQUIRE(boldFace);
  REQUIRE(defaults.publish(*regularFace, *boldFace, 15) == kstd::error_code{});

  const UiFont font = defaults.snapshot();
  REQUIRE(font.regular->stats().renders == 0);
  REQUIRE(font.bold->stats().renders == 0);
  for (uint32_t style = 0; style < 2; ++style) {
    for (uint32_t codepoint = UiGlyphs::FirstCodepoint;
         codepoint < UiGlyphs::FirstCodepoint + UiGlyphs::Count; ++codepoint)
      REQUIRE_FALSE(font.ascii->slot_ready(style, codepoint));
    REQUIRE_FALSE(font.ascii->slot_ready(style, 0xfffd));
  }

  for (uint32_t style = 0; style < 2; ++style) {
    uint64_t inkAbove = 0, inkBelow = 0;
    for (const auto &glyph : font.ascii->measurements[style]) {
      const int64_t below = static_cast<int64_t>(glyph.height) - glyph.top;
      if (glyph.top > 0 && static_cast<uint64_t>(glyph.top) > inkAbove)
        inkAbove = static_cast<uint64_t>(glyph.top);
      if (below > 0 && static_cast<uint64_t>(below) > inkBelow)
        inkBelow = static_cast<uint64_t>(below);
    }
    const uint64_t above = font.ascii->ascent[style] > inkAbove
                              ? font.ascii->ascent[style] : inkAbove;
    const uint64_t below = font.ascii->descent[style] > inkBelow
                               ? font.ascii->descent[style] : inkBelow;
    const uint64_t metricHeight = static_cast<uint64_t>(font.ascii->ascent[style]) +
                                  font.ascii->descent[style] + font.ascii->lineGap[style];
    const uint64_t expectedHeight = metricHeight > above + below
                                        ? metricHeight : above + below;
    REQUIRE(font.ascii->textAbove[style] == static_cast<int32_t>(above));
    REQUIRE(font.ascii->textBelow[style] == static_cast<int32_t>(below));
    REQUIRE(font.ascii->textHeight[style] == static_cast<int32_t>(expectedHeight));
  }

  uint8_t actual[64 * 32]{};
  uint8_t expected[64 * 32]{};
  const kernel::user::UiText chrome = kernel::user::UiText::of(kernel::font::UiFontHandle::adopt(kernel::font::UiFont(font)));
  const int32_t bitmapY = (chrome.text_height() -
                           static_cast<int32_t>(kernel::gfx::kFontCellHeight)) / 2;
  {
    kernel::user::Guard sceneLock;
    chrome.draw(0, 0, "Hello", 5, false, 1, 0, false,
                [&](int64_t left, int64_t top, int64_t right, int64_t bottom, uint32_t color) {
                  for (int64_t y = top; y < bottom; ++y)
                    for (int64_t x = left; x < right; ++x)
                      if (x >= 0 && x < 64 && y >= 0 && y < 32)
                        actual[y * 64 + x] = static_cast<uint8_t>(color);
                });
  }
  kernel::gfx::DrawBitmapText(0, bitmapY, "Hello", 5, 1, 0, false,
                              [&](int64_t left, int64_t top, int64_t right,
                                  int64_t bottom, uint32_t color) {
                                for (int64_t y = top; y < bottom; ++y)
                                  for (int64_t x = left; x < right; ++x)
                                    if (x >= 0 && x < 64 && y >= 0 && y < 32)
                                      expected[y * 64 + x] = static_cast<uint8_t>(color);
                              });
  for (size_t i = 0; i < sizeof(actual); ++i) REQUIRE(actual[i] == expected[i]);
  REQUIRE(font.regular->stats().renders == 0);
  REQUIRE_FALSE(font.ascii->slot_ready(0, 'H'));

  TextRun hello;
  REQUIRE(layout_text(*font.regular, "Hello World", 11, hello) == kstd::error_code{});
  REQUIRE(font.regular->stats().renders == 7);
  REQUIRE(hello.glyphs.size() == 11);
  REQUIRE(hello.glyphs[5]->width == 0);
  REQUIRE(hello.glyphs[5]->height == 0);
  REQUIRE(hello.glyphs[5]->advance > 0);

  auto nonAscii = Realization::create(registry.acquire(*regularFace), 15, HintPolicy::Hinted);
  REQUIRE(nonAscii);
  TextRun repeated;
  REQUIRE(layout_text(**nonAscii, "\xc3\xa9\xc3\xa9", 4, repeated) == kstd::error_code{});
  REQUIRE(repeated.glyphs.size() == 2);
  REQUIRE(repeated.glyphs[0].get() == repeated.glyphs[1].get());
  REQUIRE((*nonAscii)->stats().renders == 1);

  TextRun repeatedControls;
  REQUIRE(layout_text(**nonAscii, "\x01\x02", 2, repeatedControls) == kstd::error_code{});
  REQUIRE(repeatedControls.glyphIds.size() == 2);
  REQUIRE(repeatedControls.glyphIds[0] == 0);
  REQUIRE(repeatedControls.glyphIds[1] == 0);
  REQUIRE(repeatedControls.glyphs[0].get() == repeatedControls.glyphs[1].get());
}

TEST_CASE("default glyph slots retry failures and publish concurrent fills once", "[font][face]") {
  FaceRegistry registry;
  DefaultFont defaults(registry);
  uint32_t validation = 0;
  const auto regularFace = publish_font_resource(registry, regular(), validation);
  const auto boldFace = publish_font_resource(registry, bold(), validation);
  REQUIRE(regularFace);
  REQUIRE(boldFace);
  REQUIRE(defaults.publish(*regularFace, *boldFace, 15) == kstd::error_code{});
  const UiFont font = defaults.snapshot();

  constexpr uint32_t style = 0;
  constexpr uint32_t codepoint = 'H';
  const size_t index = codepoint - UiGlyphs::FirstCodepoint;
  const uint32_t originalGlyphId = font.ascii->glyphIds[style][index];
  font.ascii->glyphIds[style][index] = UINT32_MAX;
  const auto failed = font.ascii->glyph(style, codepoint);
  REQUIRE_FALSE(failed);
  REQUIRE(failed.error() == glyph::Error::InvalidGlyph);
  REQUIRE_FALSE(font.ascii->slot_ready(style, codepoint));
  REQUIRE(font.regular->stats().renders == 0);

  font.ascii->glyphIds[style][index] = originalGlyphId;
  constexpr size_t workerCount = 8;
  std::atomic<size_t> ready{0};
  std::atomic<bool> start{false};
  std::array<Ref<GlyphMask>, workerCount> masks{};
  std::array<bool, workerCount> succeeded{};
  std::array<std::thread, workerCount> workers;
  for (size_t i = 0; i < workerCount; ++i) {
    workers[i] = std::thread([&, i] {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
      auto mask = font.ascii->glyph(style, codepoint);
      if (mask) {
        masks[i] = *mask;
        succeeded[i] = true;
      }
    });
  }
  while (ready.load(std::memory_order_acquire) != workerCount)
    std::this_thread::yield();
  start.store(true, std::memory_order_release);
  for (auto &worker : workers) worker.join();

  for (size_t i = 0; i < workerCount; ++i) REQUIRE(succeeded[i]);
  REQUIRE(font.ascii->slot_ready(style, codepoint));
  for (size_t i = 1; i < workerCount; ++i)
    REQUIRE(masks[i].get() == masks[0].get());
  REQUIRE(font.regular->stats().renders == 1);
}

TEST_CASE("text layout maps UTF-8 through the cmap and sums advances", "[font][face]") {
  FaceRegistry registry;
  uint32_t validation = 0;
  auto handle = publish_font_resource(registry, regular(), validation);
  REQUIRE(handle.has_value());
  auto face = registry.acquire(*handle);
  auto realization = Realization::create(face, 16, HintPolicy::Hinted);
  REQUIRE(realization.has_value());

  REQUIRE(face->glyphFor('A') != 0);
  REQUIRE(face->glyphFor('A') != face->glyphFor('B'));
  REQUIRE(face->glyphFor(0x10ffff) == 0);

  TextRun run;
  REQUIRE(layout_text(**realization, "AB", 2, run) == kstd::error_code{});
  REQUIRE(run.glyphs.size() == 2);
  REQUIRE(run.width == run.glyphs[0]->advance + run.glyphs[1]->advance);
  REQUIRE(run.glyphs[0]->advance > 0);

  // U+00E9 as UTF-8 is one glyph; a lone continuation byte is one replacement glyph.
  REQUIRE(layout_text(**realization, "\xc3\xa9", 2, run) == kstd::error_code{});
  REQUIRE(run.glyphs.size() == 1);
  REQUIRE(layout_text(**realization, "\x80", 1, run) == kstd::error_code{});
  REQUIRE(run.glyphs.size() == 1);
  REQUIRE(layout_text(**realization, "\xc3", 1, run) == kstd::error_code{});
  REQUIRE(run.glyphs.size() == 1);

  REQUIRE(layout_text(**realization, "", 0, run) == kstd::error_code{});
  REQUIRE(run.glyphs.size() == 0);
  REQUIRE(run.width == 0);

  kstd::vector<char> longText;
  for (size_t i = 0; i <= MaxTextBytes; ++i) longText.push_back('A');
  REQUIRE(layout_text(**realization, longText.data(), longText.size(), run) == kernel::KernelError::InvalidSize);
  REQUIRE(run.glyphs.size() == 0);
}

TEST_CASE("shared UTF-8 decoder and bitmap glyph masks preserve the bitmap face", "[font][face]") {
  const uint8_t text[] = {'c', 'a', 'f', 0xc3, 0xa9};
  size_t offset = 0;
  const uint32_t expected[] = {'c', 'a', 'f', 0xe9};
  for (uint32_t codepoint : expected) {
    const auto decoded = decode_utf8(text + offset, sizeof(text) - offset);
    REQUIRE(decoded.codepoint == codepoint);
    offset += decoded.length;
  }
  REQUIRE(offset == sizeof(text));

  const auto bitmap = builtin_bitmap_glyph('I');
  REQUIRE(bitmap);
  REQUIRE((*bitmap)->left == 0);
  REQUIRE((*bitmap)->top == 14);
  REQUIRE((*bitmap)->width == 8);
  REQUIRE((*bitmap)->height == 14);
  REQUIRE((*bitmap)->advance == 8);
  for (uint32_t row = 0; row < 7; ++row) {
    const uint8_t source = kernel::gfx::BitmapGlyphRow('I', row);
    for (uint32_t column = 0; column < 5; ++column) {
      const bool expectedPixel = (source & (16u >> column)) != 0;
      const uint32_t x = column + 1;
      for (uint32_t subrow = 0; subrow < 2; ++subrow) {
        const uint32_t y = row * 2 + subrow;
        const bool actualPixel = ((*bitmap)->bits[y] & (0x80u >> x)) != 0;
        REQUIRE(actualPixel == expectedPixel);
      }
    }
  }
  const auto fallback = builtin_bitmap_glyph(0x1f642);
  const auto question = builtin_bitmap_glyph('?');
  REQUIRE(fallback);
  REQUIRE(question);
  REQUIRE((*fallback)->bits.size() == (*question)->bits.size());
  for (size_t i = 0; i < (*question)->bits.size(); ++i)
    REQUIRE((*fallback)->bits[i] == (*question)->bits[i]);
}

TEST_CASE("chrome text uses pinned masks and falls back to the bitmap font", "[font][face]") {
  using kernel::user::UiText;
  FaceRegistry registry;
  DefaultFont defaults(registry);
  uint32_t validation = 0;
  auto r = publish_font_resource(registry, regular(), validation);
  auto b = publish_font_resource(registry, bold(), validation);
  REQUIRE(r.has_value());
  REQUIRE(b.has_value());

  const UiText bitmap = UiText::of(kernel::font::UiFontHandle::adopt(defaults.snapshot()));
  REQUIRE_FALSE(bitmap.uses_default_font("Hi", 2, false));
  REQUIRE(bitmap.width("Hi", 2, false) == 16);
  REQUIRE(bitmap.fit("Hello", 5, false, 20) == 2);

  REQUIRE(defaults.publish(*r, *b, 12) == kstd::error_code{});
  const UiText ui = UiText::of(kernel::font::UiFontHandle::adopt(defaults.snapshot()));
  REQUIRE_FALSE(ui.uses_default_font("Hello", 5, false));
  ui.prewarm("Hello", 5);
  ui.prewarm("Hello", 5, true);
  REQUIRE(ui.uses_default_font("Hello", 5, false));
  REQUIRE(ui.uses_default_font("Hello", 5, true));
  REQUIRE_FALSE(ui.uses_default_font("caf\xc3\xa9", 5, false));
  REQUIRE(ui.width("caf\xc3\xa9", 5, false) == 40);

  const int32_t whole = ui.width("Hello", 5, false);
  REQUIRE(whole > 0);
  REQUIRE(whole != 40);
  REQUIRE(ui.fit("Hello", 5, false, whole) == 5);
  const size_t fitted = ui.fit("Hello", 5, false, whole - 1);
  REQUIRE(fitted < 5);
  REQUIRE(ui.width("Hello", fitted, false) <= whole - 1);

  int inked = 0;
  int32_t minY = 1000, maxY = -1000;
  ui.draw(0, 0, "Hello", 5, false, 7, 1, false, [&](int64_t, int64_t t, int64_t, int64_t bottom, uint32_t color) {
    REQUIRE(color == 7);
    ++inked;
    minY = static_cast<int32_t>(t < minY ? t : minY);
    maxY = static_cast<int32_t>(bottom > maxY ? bottom : maxY);
  });
  REQUIRE(inked > 0);
  REQUIRE(minY >= 0);
  REQUIRE(maxY <= ui.text_height());

  const int32_t previousHeight = ui.text_height();
  REQUIRE(defaults.publish(*r, *b, 40) == kstd::error_code{});
  const UiText larger = UiText::of(kernel::font::UiFontHandle::adopt(defaults.snapshot()));
  larger.prewarm("Hello", 5);
  REQUIRE(larger.uses_default_font("Hello", 5, false));
  REQUIRE(larger.text_height() > previousHeight);
}

TEST_CASE("menu text derives rows from regular mask ink and paints pinned pixels", "[font][menu]") {
  using kernel::user::UiText;
  FaceRegistry registry;
  DefaultFont defaults(registry);
  uint32_t validation = 0;
  const auto regularFace = publish_font_resource(registry, regular(), validation);
  const auto boldFace = publish_font_resource(registry, bold(), validation);
  REQUIRE(regularFace);
  REQUIRE(boldFace);

  for (const uint32_t ppem : {15u, 24u}) {
    REQUIRE(defaults.publish(*regularFace, *boldFace, ppem) == kstd::error_code{});
    auto font = defaults.snapshot();
    undos::font::PixelLineMetrics metrics{};
    REQUIRE(font.regular->lineMetrics(metrics) == kstd::error_code{});
    REQUIRE(metrics.ascent == (ppem == 15 ? 15u : 24u));
    REQUIRE(metrics.descent == (ppem == 15 ? 5u : 8u));

    uint64_t inkAbove = 0;
    uint64_t inkBelow = 0;
    for (const auto &mask : font.ascii->measurements[0]) {
      const int64_t below = static_cast<int64_t>(mask.height) - mask.top;
      if (mask.top > 0 && static_cast<uint64_t>(mask.top) > inkAbove)
        inkAbove = static_cast<uint64_t>(mask.top);
      if (below > 0 && static_cast<uint64_t>(below) > inkBelow)
        inkBelow = static_cast<uint64_t>(below);
    }
    const uint64_t above = font.ascii->ascent[0] > inkAbove ? font.ascii->ascent[0] : inkAbove;
    const uint64_t below = font.ascii->descent[0] > inkBelow ? font.ascii->descent[0] : inkBelow;
    const uint64_t safeHeight = above + below;
    const uint64_t metricHeight = static_cast<uint64_t>(metrics.ascent) +
                                  metrics.descent + metrics.lineGap;
    const uint64_t textHeight = safeHeight > metricHeight ? safeHeight : metricHeight;
    const int32_t expectedRow = static_cast<int32_t>(
        (textHeight > kernel::gfx::kFontCellHeight
             ? textHeight : kernel::gfx::kFontCellHeight) + 4);
    const int32_t minimumRow = ppem == 15 ? 24 : 36;
    REQUIRE(font.ascii->textAbove[0] == static_cast<int32_t>(above));
    REQUIRE(font.ascii->textBelow[0] == static_cast<int32_t>(below));
    const UiText ui = UiText::of(kernel::font::UiFontHandle::adopt(kernel::font::UiFont(font)));
    ui.prewarm("Agjy", 4);
    REQUIRE(ui.row_height() == expectedRow);
    REQUIRE(ui.row_height() >= minimumRow);
    REQUIRE(ui.row_height() == minimumRow);

    constexpr int width = 256;
    constexpr int height = 128;
    constexpr int originX = 12;
    constexpr int boxTop = 7;
    uint8_t actual[width * height]{};
    uint8_t expected[width * height]{};
    const char text[] = "Agjy";
    ui.draw(originX, boxTop, text, sizeof(text) - 1, false, 1, 0, false,
            [&](int64_t left, int64_t top, int64_t right, int64_t bottom, uint32_t color) {
              for (int64_t y = top; y < bottom; ++y)
                for (int64_t x = left; x < right; ++x)
                  if (x >= 0 && x < width && y >= 0 && y < height)
                    actual[y * width + x] = static_cast<uint8_t>(color);
            });
    int32_t pen = originX;
    const int32_t baseline = boxTop + font.ascii->textAbove[0];
    for (const char ch : text) {
      if (!ch) break;
      const auto retained = font.ascii->ready_glyph(0, static_cast<uint8_t>(ch));
      REQUIRE(retained);
      const auto &mask = *retained;
      for (uint32_t row = 0; row < mask.height; ++row) {
        const int32_t y = baseline - mask.top + static_cast<int32_t>(row);
        for (uint32_t col = 0; col < mask.width; ++col) {
          if (mask.bits[row * mask.stride + col / 8] & (0x80u >> (col % 8))) {
            const int32_t x = pen + mask.left + static_cast<int32_t>(col);
            if (x >= 0 && x < width && y >= 0 && y < height) expected[y * width + x] = 1;
          }
        }
      }
      pen += mask.advance;
    }
    for (size_t i = 0; i < sizeof(actual); ++i) REQUIRE(actual[i] == expected[i]);
  }

  UiText bitmap = UiText::of({});
  REQUIRE(bitmap.row_height() == 20);
  REQUIRE(bitmap.text_height() == 16);
  REQUIRE_FALSE(bitmap.uses_default_font("A", 1, false));

  REQUIRE(defaults.publish(*regularFace, *boldFace, 24) == kstd::error_code{});
  const UiText larger = UiText::of(kernel::font::UiFontHandle::adopt(defaults.snapshot()));
  larger.prewarm("Hello", 5);
  constexpr int width = 96;
  constexpr int height = 96;
  uint8_t actual[width * height]{};
  uint8_t expected[width * height]{};
  constexpr int32_t textTop = 8;
  constexpr char fallback[] = "\xc3\xa9";
  REQUIRE_FALSE(larger.uses_default_font(fallback, sizeof(fallback) - 1, false));
  larger.draw(4, textTop, fallback, sizeof(fallback) - 1, false, 1, 0, false,
              [&](int64_t left, int64_t top, int64_t right, int64_t bottom, uint32_t color) {
                for (int64_t y = top; y < bottom; ++y)
                  for (int64_t x = left; x < right; ++x)
                    if (x >= 0 && x < width && y >= 0 && y < height)
                      actual[y * width + x] = static_cast<uint8_t>(color);
              });
  kernel::gfx::DrawBitmapText(4, textTop + (larger.text_height() -
                              static_cast<int32_t>(kernel::gfx::kFontCellHeight)) / 2,
                              fallback, sizeof(fallback) - 1, 1, 0, false,
                              [&](int64_t left, int64_t top, int64_t right, int64_t bottom, uint32_t color) {
                                for (int64_t y = top; y < bottom; ++y)
                                  for (int64_t x = left; x < right; ++x)
                                    if (x >= 0 && x < width && y >= 0 && y < height)
                                      expected[y * width + x] = static_cast<uint8_t>(color);
                              });
  for (size_t i = 0; i < sizeof(actual); ++i) REQUIRE(actual[i] == expected[i]);
}
