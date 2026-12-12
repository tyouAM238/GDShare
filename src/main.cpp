#include <Geode/Geode.hpp>
#include <Geode/modify/LevelBrowserLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/EditLevelLayer.hpp>
#include <Geode/modify/LevelListLayer.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/utils/async.hpp>
#include <asp/fs/fs.hpp>
#include <asp/fs/std.hpp>

// GMD API: the dependency header (Geode 6 layout, then the old layout), or a copy inside src/gmd/
#if __has_include(<hjfod.gmd-api/GMD.hpp>)
    #include <hjfod.gmd-api/GMD.hpp>
#elif __has_include(<hjfod.gmd-api/include/GMD.hpp>)
    #include <hjfod.gmd-api/include/GMD.hpp>
#else
    #include "gmd/GMD.hpp"
#endif

using namespace geode::prelude;
using namespace gmd;

static auto IMPORT_PICK_OPTIONS = file::FilePickOptions {
    std::nullopt,
    {
        {
            "GD Level Files",
            { "*.gmd", "*.gmdl", "*.gmd2", "*.lvl" } // importing gmd2 and lvl files work (also pls thank me (fijiaura) in the changelog)
        }
    }
};

static auto EXPORT_FOLDER_OPTIONS = file::FilePickOptions {
    std::nullopt,
    {
        {
            "Folders",
            { "" }
        }
    }
};

// Calls a GMD API function with a path. Geode 6 paths are asp::fs::Path; depending on how the GMD API
// was ported its functions take that or a std::filesystem::path, so both are tried.
template <class F>
static auto withGmdPath(asp::fs::Path const& path, F&& call) {
    if constexpr (requires { call(path); }) {
        return call(path);
    }
    else {
        // toStdPath() returns a Result<std::filesystem::path>; the GMD API wants the plain path
        return call(path.toStdPath().unwrapOrDefault());
    }
}

template <class L>
static arc::Future<file::PickResult> promptExportLevel(L* level) {
    auto opts = IMPORT_PICK_OPTIONS;
    if constexpr (std::is_same_v<L, GJLevelList>) {
        opts.defaultPath = asp::fs::Path(std::string(level->m_listName) + ".gmdl");
    }
    else {
        opts.defaultPath = asp::fs::Path(std::string(level->m_levelName) + ".gmd");
    }
    return file::pick(file::PickMode::SaveFile, opts);
}
// The location from the file picker is often outside the app's sandbox on iOS and can't be written to
// ("PermissionDenied"). In that case export into the mod's own save folder instead, which is visible
// in the Files app, and update `path` to where the file really went.
static bool s_exportUsedFallback = false;

template <class L>
static std::optional<std::string> exportOne(L* level, asp::fs::Path& path) {
    auto err = exportToPath(level, path);
    if (!err) return err;
    if (err->find("PermissionDenied") == std::string::npos &&
        err->find("not permitted") == std::string::npos) {
        return err;
    }

    std::string name;
    std::string ext;
    if constexpr (std::is_same_v<L, GJLevelList>) {
        name = std::string(level->m_listName);
        ext = ".gmdl";
    }
    else {
        name = std::string(level->m_levelName);
        ext = ".gmd";
    }
    for (auto& c : name) {
        if (std::string_view("\\/:*?\"<>|").find(c) != std::string_view::npos) c = '_';
    }
    if (name.empty()) name = "level";

    auto dir = Mod::get()->getSaveDir() / "exports";
    (void)asp::fs::createDirAll(dir);
    asp::fs::Path fallback = dir / (name + ext);

    auto err2 = exportToPath(level, fallback);
    if (err2) return err; // report the original error
    path = fallback;
    s_exportUsedFallback = true;
    return std::nullopt;
}
template <class L>
static std::optional<std::string> exportToPath(L* level, asp::fs::Path const& path) {
    std::optional<std::string> err;
    if constexpr (std::is_same_v<L, GJLevelList>) {
        err = withGmdPath(path, [&](auto const& p) -> decltype(gmd::exportListAsGmd(level, p)) {
            return gmd::exportListAsGmd(level, p);
        }).err();
    }
    else {
        err = withGmdPath(path, [&](auto const& p) -> decltype(gmd::exportLevelAsGmd(level, p)) {
            return gmd::exportLevelAsGmd(level, p);
        }).err();
    }
    return err;
}

template <class L>
static void onExportFilePick(L* level, file::PickResult result) {
    if (result.isOk()) {
        auto path = std::move(result).unwrap();
        if (!path) return;
        s_exportUsedFallback = false;
        auto err = exportOne(level, *path);
        if (!err) {
            std::string message = std::is_same_v<L, GJLevelList> ?
                "Succesfully exported list" :
                "Succesfully exported level";
            if (s_exportUsedFallback) {
                message += fmt::format(
                    "\n\nThe location you picked can't be written to, so the file was saved here instead:\n{}",
                    std::string(path->string())
                );
            }
            createQuickPopup(
                "Exported",
                message,
                "OK", "Open File",
                [path](auto, bool btn2) {
                    if (btn2) file::openFolder(*path);
                }
            );
        }
        else {
            FLAlertLayer::create(
                "Error",
                "Unable to export: " + err.value(),
                "OK"
            )->show();
        }
    }
    else {
        FLAlertLayer::create("Error Exporting", result.unwrapErr(), "OK")->show();
    }
}

template <class L>
static void exportMany(std::vector<L*> levels, file::PickResult result) {
    if (result.isOk()) {
        auto optPath = std::move(result).unwrap();
        if (!optPath) return;
        auto path = std::move(*optPath);

        std::vector<std::string> errs;
        for (auto level : levels) {
            std::optional<std::string> err;
            if constexpr (std::is_same_v<L, GJLevelList>) {
                asp::fs::Path target = path / (std::string(level->m_listName) + ".gmdl");
                err = exportOne(level, target);
            }
            else {
                asp::fs::Path target = path / (std::string(level->m_levelName) + ".gmd");
                err = exportOne(level, target);
            }
            if (err) errs.push_back(*err);
        }

        size_t successCount = levels.size() - errs.size();
        auto successPortion = fmt::format(
            "Succesfully exported {} {}{}",
            successCount,
            (std::is_same_v<L, GJLevelList> ? "list" : "level"),
            successCount == 1 ? "" : "s"
        );
        if (errs.empty()) {
            createQuickPopup(
                "Exported",
                successPortion,
                "OK", "Open Folder",
                [path](auto, bool btn2) {
                    if (btn2) file::openFolder(path);
                }
            );
        }
        else {
            auto formattedErrsAndSuccess = fmt::format("Several errors occurred:\n- {}\n\n{}", fmt::join(errs, "\n- "), successPortion);
            createQuickPopup(
                "Exported with Errors",
                formattedErrsAndSuccess,
                "OK", "Open Folder",
                [path](auto, bool btn2) {
                    if (btn2) file::openFolder(path);
                }
            );
        }
    }
    else {
        FLAlertLayer::create("Error Exporting", result.unwrapErr(), "OK")->show();
    }
}

struct $modify(ExportMyLevelLayer, EditLevelLayer) {
    struct Fields {
        async::TaskHolder<file::PickResult> pickListener;
    };

    $override
    bool init(GJGameLevel* level) {
        if (!EditLevelLayer::init(level))
            return false;

        auto menu = this->getChildByID("level-actions-menu");
        if (menu) {
            auto btn = CCMenuItemSpriteExtra::create(
                CircleButtonSprite::createWithSpriteFrameName(
                    "file.png"_spr, .8f,
                    CircleBaseColor::Green,
                    CircleBaseSize::MediumAlt
                ),
                this, menu_selector(ExportMyLevelLayer::onExport)
            );
            btn->setID("export-button"_spr);
            menu->addChild(btn);
            menu->updateLayout();
        }

        return true;
    }

    void onExport(CCObject*) {
        m_fields->pickListener.spawn(
            promptExportLevel(m_level),
            [level = m_level](file::PickResult ev) {
                onExportFilePick(level, std::move(ev));
            }
        );
    }
};

struct $modify(ExportOnlineLevelLayer, LevelInfoLayer) {
    struct Fields {
        async::TaskHolder<file::PickResult> pickListener;
    };

    $override
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge))
            return false;

        auto menu = this->getChildByID("left-side-menu");
        if (menu) {
            auto btn = CCMenuItemSpriteExtra::create(
                CircleButtonSprite::createWithSpriteFrameName(
                    "file.png"_spr, .8f,
                    CircleBaseColor::Green,
                    CircleBaseSize::Medium
                ),
                this, menu_selector(ExportOnlineLevelLayer::onExport)
            );
            btn->setID("export-button"_spr);
            menu->addChild(btn);
            menu->updateLayout();
        }

        return true;
    }

    void onExport(CCObject*) {
        m_fields->pickListener.spawn(
            promptExportLevel(m_level),
            [level = m_level](file::PickResult ev) {
                onExportFilePick(level, std::move(ev));
            }
        );
    }
};

struct $modify(ImportLayer, LevelBrowserLayer) {
    struct Fields {
        async::TaskHolder<file::PickManyResult> importListener;
        async::TaskHolder<file::PickResult> exportListener;
    };

    static void importFiles(std::vector<asp::fs::Path> const& paths) {
        for (auto const& path : paths) {
            auto kind = withGmdPath(path, [](auto const& p) -> decltype(getGmdFileKind(p)) {
                return getGmdFileKind(p);
            });
            switch (kind) {
                case GmdFileKind::List: {
                    auto res = withGmdPath(path, [](auto const& p) -> decltype(gmd::importGmdAsList(p)) {
                        return gmd::importGmdAsList(p);
                    });
                    if (res) {
                        LocalLevelManager::get()->m_localLists->insertObject(*res, 0);
                    }
                    else {
                        return FLAlertLayer::create("Error Importing", res.unwrapErr(), "OK")->show();
                    }
                } break;

                case GmdFileKind::Level: {
                    auto res = withGmdPath(path, [](auto const& p) -> decltype(gmd::importGmdAsLevel(p)) {
                        return gmd::importGmdAsLevel(p);
                    });
                    if (res) {
                        LocalLevelManager::get()->m_localLevels->insertObject(*res, 0);
                    }
                    else {
                        return FLAlertLayer::create("Error Importing", res.unwrapErr(), "OK")->show();
                    }
                } break;

                case GmdFileKind::None: {
                    // todo: show popup to pick type
                    return FLAlertLayer::create(
                        "Error Importing",
                        fmt::format("Selected file '<cp>{}</c>' is not a GMD file!", std::string(path.string())),
                        "OK"
                    )->show();
                } break;
            }
        }

        auto scene = CCScene::create();
        auto layer = LevelBrowserLayer::create(
            GJSearchObject::create(SearchType::MyLevels)
        );
        scene->addChild(layer);
        CCDirector::sharedDirector()->replaceScene(CCTransitionFade::create(.5f, scene));
    }

    void onImport(CCObject*) {
        m_fields->importListener.spawn(
            file::pickMany(IMPORT_PICK_OPTIONS),
            [](file::PickManyResult result) {
                if (result.isOk()) {
                    importFiles(std::move(result).unwrap());
                }
                else {
                    FLAlertLayer::create("Error Importing", result.unwrapErr(), "OK")->show();
                }
            }
        );
    }

    void onExport(CCObject*) {
        if (m_searchObject->m_searchType != SearchType::MyLevels) return;
        size_t count = 0;
        std::vector<GJGameLevel*> levelsForExporting = {};
        for (auto level : CCArrayExt<GJGameLevel*>(m_levels)) {
            if (!level->m_selected) continue;
            count += 1;
            levelsForExporting.push_back(level);
        }
        if (count < 1 || levelsForExporting.empty()) {
            FLAlertLayer::create("Nothing here...", "No levels selected for export.", "OK")->show();
        }
        else {
            m_fields->exportListener.spawn(
                file::pick(file::PickMode::OpenFolder, EXPORT_FOLDER_OPTIONS),
                [levelsForExporting](file::PickResult r) {
                    exportMany(levelsForExporting, std::move(r));
                }
            );
        }
    }

    $override
    bool init(GJSearchObject* search) {
        if (!LevelBrowserLayer::init(search))
            return false;

        if (search->m_searchType == SearchType::MyLevels || search->m_searchType == SearchType::MyLists) {
            auto btnMenu = this->getChildByID("new-level-menu");

            auto importBtn = CCMenuItemSpriteExtra::create(
                CircleButtonSprite::createWithSpriteFrameName(
                    "file.png"_spr, .85f,
                    CircleBaseColor::Pink,
                    CircleBaseSize::Big
                ),
                this,
                menu_selector(ImportLayer::onImport)
            );
            importBtn->setID("import-level-button"_spr);

            // This one has an ID but no layout which is CRINGE
            if (search->m_searchType == SearchType::MyLists && search->m_searchIsOverlay) {
                btnMenu->addChildAtPosition(importBtn, Anchor::BottomLeft, ccp(0, 60), false);
            }
            else {
                btnMenu->addChild(importBtn);
                btnMenu->updateLayout();
            }

            auto otherBtnMenu = this->getChildByID("my-levels-menu");

            if (otherBtnMenu && search->m_searchType == SearchType::MyLevels && !search->m_searchIsOverlay) {
                auto exportBtn = CCMenuItemSpriteExtra::create(
                    CircleButtonSprite::createWithSpriteFrameName(
                        "file.png"_spr, .85f,
                        CircleBaseColor::Cyan,
                        CircleBaseSize::Big
                    ),
                    this,
                    menu_selector(ImportLayer::onExport)
                );
                exportBtn->setID("export-level-button"_spr);
                otherBtnMenu->addChild(exportBtn);
                otherBtnMenu->updateLayout();
            }
        }

        return true;
    }
};

struct $modify(ExportListLayer, LevelListLayer) {
    struct Fields {
        async::TaskHolder<file::PickResult> pickListener;
    };

    $override
    bool init(GJLevelList* level) {
        if (!LevelListLayer::init(level))
            return false;

        if (auto menu = this->getChildByID("left-side-menu")) {
            auto btn = CCMenuItemSpriteExtra::create(
                CircleButtonSprite::createWithSpriteFrameName(
                    "file.png"_spr, .8f,
                    CircleBaseColor::Green,
                    CircleBaseSize::Medium
                ),
                this, menu_selector(ExportListLayer::onExport)
            );
            btn->setID("export-button"_spr);
            menu->addChild(btn);
            menu->updateLayout();
        }

        return true;
    }

    void onExport(CCObject*) {
        m_fields->pickListener.spawn(
            promptExportLevel(m_levelList),
            [list = m_levelList](file::PickResult ev) {
                onExportFilePick(list, std::move(ev));
            }
        );
    }
};
