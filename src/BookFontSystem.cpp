#include "BookFontSystem.h"

#if CROSSINK_SCALABLE_FONTS
#include <Epub.h>
#include <Epub/css/CssStyle.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#include "CrossPointSettings.h"
#include "SdCardFontSystem.h"

BookFontSystem bookFontSystem;

int BookFontSystem::fontId(const uint32_t family, const uint8_t points) {
  // A stable ID is useful for the renderer; page caches retain the CSS family instead.
  return static_cast<int>((family * 16777619U ^ points ^ 0x424b4600U) | 0x80000000U);
}

void BookFontSystem::close() {
  if (renderer_) {
    renderer_->setBookFontResolver(nullptr, nullptr);
    for (size_t i = 0; i < faceCount_; ++i) {
      if (!faces_[i].registered) continue;
      for (uint8_t points = ScalableContentMinPointSize; points <= ScalableContentMaxPointSize; ++points)
        renderer_->removeFont(fontId(faces_[i].family, points));
    }
  }
  for (auto& face : faces_) face = Face{};
  faceCount_ = 0;
  signature_ = 0;
  requestedFaces_ = 0;
  genericFontsMask_ = 0;
  mappingSignature_ = 0;
  remainingBytes_ = 4U * 1024U * 1024U;
  renderer_ = nullptr;
  book_ = nullptr;
}

void BookFontSystem::ensure(Epub& epub, GfxRenderer& renderer, const bool enabled) {
  if (!enabled) {
    close();
    return;
  }
  // Reopen when the generic-family mapping changed with the book open (face slots are positional).
  if (book_ == &epub && mappingSignature_ == currentMappingSignature()) return;
  open(epub, renderer);
  book_ = &epub;
}

uint32_t BookFontSystem::currentMappingSignature() {
  uint32_t hash = 2166136261U;
  for (const auto& name : SETTINGS.genericFontNames) {
    for (const char* c = name; *c; ++c) hash = (hash ^ static_cast<unsigned char>(*c)) * 16777619U;
    hash = (hash ^ 0U) * 16777619U;
  }
  // A mapping equal to the reader font is skipped, so the reader font is part of the identity.
  for (const char* c = SETTINGS.sdFontFamilyName; *c; ++c) hash = (hash ^ static_cast<unsigned char>(*c)) * 16777619U;
  return (hash ^ SETTINGS.preferFamilyFonts) * 16777619U;
}

void BookFontSystem::open(Epub& epub, GfxRenderer& renderer) {
  close();
  std::vector<CssFontFace> faces;
  const bool bookFaces = CssParser::loadFontFaces(epub.getCachePath(), faces);
  mappingSignature_ = currentMappingSignature();
  const bool anyMapped = std::any_of(std::begin(SETTINGS.genericFontNames), std::end(SETTINGS.genericFontNames),
                                     [](const char* name) { return name[0] != '\0'; });
  if (!bookFaces && !anyMapped) return;
  renderer_ = &renderer;
  book_ = &epub;
  // Invalidate layouts that fell back before Adobe font obfuscation support.
  signature_ = (2166136261U ^ 1U) * 16777619U;
  // Keep the bounded CSS paths for this session; font bytes are admitted only on demand.
  for (auto& source : faces) {
    const uint8_t style = (source.bold ? 1 : 0) | (source.italic ? 2 : 0);
    bool duplicate = false;
    for (size_t j = 0; j < faceCount_; ++j)
      if (faces_[j].family == source.family && faces_[j].style == style) duplicate = true;
    if (duplicate) continue;
    auto& face = faces_[faceCount_++];
    face.family = source.family;
    face.style = style;
    face.href = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(source.href));
    for (const uint32_t value : {face.family, static_cast<uint32_t>(style)})
      signature_ = (signature_ ^ value) * 16777619U;
    for (const unsigned char c : face.href) signature_ = (signature_ ^ c) * 16777619U;
    signature_ = (signature_ ^ 0U) * 16777619U;
  }
  addMappedFamilies();
  // Prefer My Family Fonts changes which family words use, so it is part of the layout identity.
  if (genericFontsMask_ != 0 && SETTINGS.preferFamilyFonts) signature_ = (signature_ ^ 0x80U) * 16777619U;
  renderer.setBookFontResolver(
      this,
      [](void* ctx, uint32_t family, uint8_t points) {
        return static_cast<BookFontSystem*>(ctx)->resolve(family, points);
      },
      [](void* ctx) { return static_cast<BookFontSystem*>(ctx)->requestedFaces(); },
      [](void* ctx) { return static_cast<BookFontSystem*>(ctx)->loadedFaces(); },
      [](void* ctx, uint32_t mask) { return static_cast<BookFontSystem*>(ctx)->faceSignature(mask); },
      [](void* ctx, uint32_t mask, uint32_t loaded, uint32_t signature) {
        return static_cast<BookFontSystem*>(ctx)->restoreFaces(mask, loaded, signature);
      });
}

// The installed fonts mapped to CSS generic families (Reader > Font Options) join after the book's
// faces, in the face slots the book leaves free, under genericFamilyId(). Ported from CrossPoint GS.
void BookFontSystem::addMappedFamilies() {
  static constexpr CssGenericFamily GENERIC[] = {CssGenericFamily::Serif, CssGenericFamily::SansSerif,
                                                 CssGenericFamily::Monospace, CssGenericFamily::Cursive};
  bool registryReady = false;
  for (size_t g = 0; g < std::size(GENERIC); ++g) {
    const char* name = SETTINGS.genericFontNames[g];
    // The reader font is already loaded: mapping a family to it changes nothing.
    if (name[0] == '\0' || strcmp(name, SETTINGS.sdFontFamilyName) == 0) continue;
    if (!registryReady) {
      sdFontSystem.ensureRegistry();
      registryReady = true;
    }
    const SdCardFontFamilyInfo* family = sdFontSystem.registry().findFamily(name);
    if (!family || !family->isScalable() || !family->ensureDetails()) {
      LOG_ERR("BKF", "Mapped family font unavailable: %s", name);
      continue;
    }
    const uint32_t id = genericFamilyId(GENERIC[g]);
    bool added = false;
    for (uint8_t style = 0; style < 4; ++style) {
      const SdCardFontFileInfo* file = family->findFile(0, style);
      if (!file) continue;
      if (faceCount_ == MaxFaces) {
        LOG_ERR("BKF", "No face slot left for mapped family font: %s", name);
        break;
      }
      auto& face = faces_[faceCount_++];
      face.family = id;
      face.style = style;
      face.fromSd = true;
      face.href = file->path;
      for (const uint32_t value : {face.family, static_cast<uint32_t>(style)})
        signature_ = (signature_ ^ value) * 16777619U;
      for (const unsigned char c : face.href) signature_ = (signature_ ^ c) * 16777619U;
      signature_ = (signature_ ^ 0U) * 16777619U;
      added = true;
    }
    if (added) genericFontsMask_ |= static_cast<uint8_t>(1U << static_cast<uint8_t>(GENERIC[g]));
  }
}

void BookFontSystem::loadFace(const size_t index) {
  auto& face = faces_[index];
  requestedFaces_ |= 1U << index;
  if (face.attempted) return;
  face.attempted = true;
  if (face.fromSd) {
    // Installed fonts open in place, like SdCardFontManager's; nothing is extracted.
    size_t size = 0;
    auto font = makeUniqueNoThrow<HalScalableFont>();
    if (!HalScalableFont::fileSize(face.href.c_str(), size) || size > remainingBytes_ ||
        !HalScalableFont::prepareFamily(size, 1) || !font || !font->openFile(face.href.c_str(), remainingBytes_)) {
      LOG_ERR("BKF", "Cannot load mapped family font: %s", face.href.c_str());
      return;
    }
    remainingBytes_ -= std::min(remainingBytes_, font->fileBytes());
    face.font = std::move(font);
    return;
  }
  size_t size = 0;
  if (!book_->getItemSize(face.href, &size) || size == 0 || size > HalScalableFont::MaxFileBytes ||
      size > remainingBytes_ || !HalScalableFont::prepareFamily(size, 1)) {
    LOG_ERR("BKF", "Skipping publisher face: %s", face.href.c_str());
    return;
  }
  const auto path = book_->getCachePath() + "/publisher-font-" + std::to_string(index);
  HalFile file;
  if (!Storage.openFileForWrite("BKF", path, file)) return;
  const bool extracted = book_->readFontContentsToStream(face.href, file, 1024) && file.size() == size;
  file.close();
  // The HAL owns the bytes; allocate one face once per session, never a duplicate extraction buffer.
  auto font = makeUniqueNoThrow<HalScalableFont>();
  if (!extracted || !font || !font->openFile(path.c_str(), size)) {
    LOG_ERR("BKF", "Cannot load publisher face: %s", face.href.c_str());
    Storage.remove(path.c_str());
    return;
  }
  remainingBytes_ -= size;
  face.font = std::move(font);
}

void BookFontSystem::loadFamily(const uint32_t family) {
  for (size_t i = 0; i < faceCount_; ++i)
    if (faces_[i].family == family) loadFace(i);
  registerFamily(family);
}

void BookFontSystem::registerFamily(const uint32_t family) {
  size_t regular = MaxFaces;
  for (size_t i = 0; i < faceCount_; ++i) {
    const auto& face = faces_[i];
    if (face.family != family) continue;
    if (face.registered) return;
    if (face.font && (regular == MaxFaces || face.style == 0)) regular = i;
  }
  if (regular == MaxFaces) return;
  for (uint8_t points = ScalableContentMinPointSize; points <= ScalableContentMaxPointSize; ++points) {
    if (renderer_->getFontMap().count(fontId(family, points))) {
      LOG_ERR("BKF", "Publisher font ID collision");
      return;
    }
  }
  for (uint8_t points = ScalableContentMinPointSize; points <= ScalableContentMaxPointSize; ++points) {
    const EpdFont* styles[4] = {};
    for (size_t i = 0; i < faceCount_; ++i) {
      const auto& face = faces_[i];
      if (face.family == family && face.font) styles[face.style] = face.font->atSize(points);
    }
    if (!styles[0]) styles[0] = faces_[regular].font->atSize(points);
    renderer_->insertFont(fontId(family, points), EpdFontFamily(styles[0], styles[1], styles[2], styles[3]));
  }
  faces_[regular].registered = true;
}

int BookFontSystem::resolve(const uint32_t family, const uint8_t points) {
  if (!renderer_ || !family) return 0;
  loadFamily(family);
  for (size_t i = 0; i < faceCount_; ++i) {
    if (faces_[i].family != family || !faces_[i].registered) continue;
    const int id = fontId(family, points);
    return renderer_->getFontMap().count(id) ? id : 0;
  }
  return 0;
}

uint32_t BookFontSystem::loadedFaces() const {
  uint32_t mask = 0;
  for (size_t i = 0; i < faceCount_; ++i)
    if (faces_[i].font) mask |= 1U << i;
  return mask;
}

bool BookFontSystem::hasLoadedFamily(const uint32_t family) const {
  for (size_t i = 0; i < faceCount_; ++i)
    if (faces_[i].family == family && faces_[i].registered) return true;
  return false;
}

bool BookFontSystem::copyFamilyName(const uint32_t family, char* name, const size_t capacity) {
  if (!name || !capacity) return false;
  name[0] = '\0';
  for (size_t i = 0; i < faceCount_; ++i) {
    auto& face = faces_[i];
    if (face.family == family && face.registered && face.font) return face.font->copyFamilyName(name, capacity);
  }
  return false;
}

uint32_t BookFontSystem::faceSignature(const uint32_t mask) const {
  if (!mask) return 0;
  uint32_t hash = 2166136261U;
  for (size_t i = 0; i < faceCount_; ++i) {
    if (!(mask & (1U << i))) continue;
    const auto& face = faces_[i];
    for (const uint32_t value : {face.family, static_cast<uint32_t>(face.style),
                                 face.font ? face.font->fingerprint() : 0U, static_cast<uint32_t>(face.registered)})
      hash = (hash ^ value) * 16777619U;
  }
  return hash;
}

bool BookFontSystem::restoreFaces(const uint32_t mask, const uint32_t loaded, const uint32_t signature) {
  const uint32_t valid = faceCount_ == MaxFaces ? UINT32_MAX : (1U << faceCount_) - 1;
  if ((mask & ~valid) || (loaded & ~mask)) return false;
  // Preserve successful admissions before retrying fallbacks; CSS order can differ from reading order.
  for (const uint32_t group : {loaded, mask & ~loaded})
    for (size_t i = 0; i < faceCount_; ++i)
      if (group & (1U << i)) loadFace(i);
  for (size_t i = 0; i < faceCount_; ++i)
    if (mask & (1U << i)) registerFamily(faces_[i].family);
  return faceSignature(mask) == signature;
}
#endif
