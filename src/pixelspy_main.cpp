// PixelSpy (C++): fastest first light, then structure.
//
// Invariant: the shortest path from launch to first image on
// screen stays available as features accrete.  Loader thread
// starts before QApplication, decodes the first command-line
// image, creates a native GL context sharing with Qt's, pushes
// the texture.  Main thread builds QApplication + QOpenGLWidget
// in parallel.  QMainWindow plumbing, menus, embedded Python:
// all after first light, none intercepting this flow.
//
// Usage: pixelspy [image.jpg] [more files...]
// Env: PIXELSPY_EXIT_AFTER_FIRST_LIGHT=1 exits after first paint
// (for launch timing); waypoints always print to stdout.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <semaphore>
#include <algorithm>
#include <thread>
#include <functional>

// Raw GL entry points, loaded at runtime: Windows SDK ships only
// GL 1.1 headers (no glcorearb.h), so declare the few functions
// the loader thread needs and resolve them after context creation.
using GLenum = unsigned int;
using GLuint = unsigned int;
using GLint = int;
using GLsizei = int;
using GLsync = struct __GLsync*;
inline constexpr GLenum GL_TEXTURE_2D = 0x0DE1;
inline constexpr GLenum GL_TEXTURE_MIN_FILTER = 0x2801;
inline constexpr GLenum GL_TEXTURE_MAG_FILTER = 0x2800;
inline constexpr GLenum GL_LINEAR = 0x2601;
inline constexpr GLenum GL_UNPACK_ALIGNMENT = 0x0CF5;
inline constexpr GLenum GL_RGB = 0x1907;
inline constexpr GLenum GL_UNSIGNED_BYTE = 0x1401;
inline constexpr GLenum GL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
inline constexpr GLenum GL_SYNC_FLUSH_COMMANDS_BIT = 0x00000001;
inline constexpr unsigned long long GL_TIMEOUT_IGNORED = ~0ull;
struct RawGl {
    void (*GenTextures)(GLsizei, GLuint*);
    void (*BindTexture)(GLenum, GLuint);
    void (*TexParameteri)(GLenum, GLenum, GLint);
    void (*PixelStorei)(GLenum, GLint);
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei,
                       GLint, GLenum, GLenum, const void*);
    GLsync (*FenceSync)(GLenum, unsigned int);
    void (*Flush)();
    GLenum (*ClientWaitSync)(GLsync, unsigned int,
                             unsigned long long);
    void (*DeleteSync)(GLsync);
    void (*Finish)();
};
RawGl load_raw_gl();

#include <QApplication>
#include <QMainWindow>
#include <QImage>
#include <QIcon>
#include <QStyle>
#include <QLabel>
#include <QStatusBar>
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QFileDialog>
#include <QMessageBox>
#include <QToolButton>
#include <QPainter>
#include <QTimer>
#include <QScreen>
#include <QGuiApplication>
#include <QWidget>
#include <QSurfaceFormat>
#include "shader_source.h"
#include <QFontDatabase>
#include "ui_vimage.h"
#include <QOpenGLContext>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLVersionFunctionsFactory>
#include <QOpenGLWidget>
#if defined(__linux__)
#include <QtGui/qguiapplication_platform.h>
#include <QtGui/qopenglcontext_platform.h>
#include <GL/glx.h>
#elif defined(_WIN32)
#include <QtGui/qguiapplication_platform.h>
#include <QtGui/qopenglcontext_platform.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX  // windows.h min/max macros break std::min
#endif
#include <windows.h>
#endif

#include "image_widget_gl.h"
#include "recent_file.h"
#include "version.h"
#include "feature_toggles.h"
#ifdef _WIN32
#include <windows.h>
#include <dwmapi.h>
static void disable_window_animation(QWidget* w) {
    HWND hwnd = reinterpret_cast<HWND>(w->winId());
    BOOL disable = TRUE;
    DwmSetWindowAttribute(hwnd,
        DWMWA_TRANSITIONS_FORCEDISABLED,
        &disable, sizeof(disable));
}
#else
static void disable_window_animation(QWidget*) {}
#endif
#include "image_load.h"
#include "native_gl.h"

using Clock = std::chrono::steady_clock;



RawGl load_raw_gl() {
    RawGl gl{};
#if defined(__linux__)
    auto get = [](const char* name) {
        return glXGetProcAddressARB(
            reinterpret_cast<const unsigned char*>(name));
    };
#elif defined(_WIN32)
    auto get = [](const char* name) -> void* {
        // wglGetProcAddress serves extension entry points only;
        // core functions (glGenTextures et al.) live in
        // opengl32.dll and need GetProcAddress.  Its failure
        // values are 0, 1, 2, 3 and -1, not just nullptr.
        void* proc = reinterpret_cast<void*>(
            wglGetProcAddress(name));
        auto bits = reinterpret_cast<intptr_t>(proc);
        if (bits == 0 || bits == 1 || bits == 2 || bits == 3 ||
            bits == -1) {
            static HMODULE opengl32 =
                LoadLibraryA("opengl32.dll");
            proc = reinterpret_cast<void*>(
                GetProcAddress(opengl32, name));
        }
        return proc;
    };
#endif
#define LOAD(field) \
    gl.field = reinterpret_cast<decltype(gl.field)>( \
        get("gl" #field))
    LOAD(GenTextures); LOAD(BindTexture); LOAD(TexParameteri);
    LOAD(PixelStorei); LOAD(TexImage2D); LOAD(FenceSync);
    LOAD(Flush); LOAD(ClientWaitSync); LOAD(DeleteSync);
    LOAD(Finish);
#undef LOAD
    return gl;
}


// Raster first light: AA_ShareOpenGLContexts costs ~355 ms in
// QApplication ctor (global share context creation, measured
// 2027-01-01: raster 213 ms vs raster+share 543 ms).  So no
// shared GL before first light: paint QImage raster, then
// envelop GL widget in MainWindow after light.
class RasterWidget : public QWidget {
public:
    QImage image;
    std::function<void()> on_first_paint;
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        if (std::getenv("PIXELSPY_DEBUG_VIEWS")) {
            p.fillRect(rect(), Qt::green);
            if (!painted_) {
                painted_ = true;
                mark("raster first paint (first light, GREEN)");
                if (on_first_paint)
                    QTimer::singleShot(0, this, on_first_paint);
            }
            return;
        }
        p.fillRect(rect(), palette().color(backgroundRole()));
        if (!image.isNull()) {
            QSize sz = image.size();
            sz.scale(size(), Qt::KeepAspectRatio);
            QRect r(QPoint((width() - sz.width()) / 2,
                           (height() - sz.height()) / 2), sz);
            p.drawImage(r, image);
        }
        if (!painted_) {
            painted_ = true;
            mark("raster first paint (first light)");
            if (on_first_paint)
                QTimer::singleShot(0, this, on_first_paint);
        }
    }
private:
    bool painted_ = false;
};

int main(int argc, char** argv) {
    pixelspy_timing::entry() = Clock::now();
    std::setvbuf(stderr, nullptr, _IONBF, BUFSIZ);
    const char* path = argc > 1 ? argv[1] : nullptr;
    const bool exit_after_first_light =
        std::getenv("PIXELSPY_EXIT_AFTER_FIRST_LIGHT") != nullptr;
    mark("main entry");
    DecodedImage decoded;
    std::thread loader([&] {
        if (path) {
            decoded = load_image_rgb(path);
            mark("decoded (loader thread)");
        }
    });
    mark("loader started");
    QSurfaceFormat fmt;
    fmt.setVersion(4, 1);
    fmt.setProfile(QSurfaceFormat::CoreProfile);
    QSurfaceFormat::setDefaultFormat(fmt);
    mark("before QApplication");
#if defined(_WIN32)
    // Python: -platform windows:darkmode=2 + fusion style, so
    // Qt chrome (title/menu/tool/status) respects dark mode.
    if (!std::getenv("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "windows:darkmode=2");
#endif
    QApplication app(argc, argv);
    QApplication::setStyle("fusion");
    // Python vmg/app.py exactly:
    QApplication::setOrganizationName("rotatingpenguin.com");
    QApplication::setApplicationName("vimage");
    QApplication::setApplicationDisplayName("PixelSpy");
    app.setWindowIcon(QIcon(":/images/vimage2.ico"));
    mark("QApplication constructed");
    loader.join();
    if (path && !decoded.ok) return 1;

    // Skeletal MainWindow from the start, like python PixelSpy:
    // raster placeholder in the GL widget's slot, swap GL in
    // after first light.  Costs setupUi before light; gains no
    // window jump and surface-sync with python version.
    QMainWindow main_window;
    if (std::getenv("PIXELSPY_NATIVE_WINDOW"))
        main_window.setAttribute(Qt::WA_NativeWindow);
    Ui::MainWindow ui;
    ui.setupUi(&main_window);
    mark("setupUi done");
    ui.actionOpen->setIcon(main_window.style()->standardIcon(
        QStyle::SP_DialogOpenButton));
    ui.actionSave_As->setIcon(main_window.style()->standardIcon(
        QStyle::SP_DialogSaveButton));
    RasterWidget* raster = new RasterWidget;
    if (path) {
        raster->image = QImage(decoded.pixels.data(), decoded.width,
            decoded.height, decoded.width * 3,
            QImage::Format_RGB888).copy();
    }
    auto* placeholder = ui.imageWidgetGL;
    auto* layout = placeholder->parentWidget()->layout();
    layout->replaceWidget(placeholder, raster);
    delete placeholder;
    // Qt built-in title: document name from window file path,
    // like python setWindowFilePath.  No custom title label.
    if (path)
        main_window.setWindowFilePath(
            QString::fromLocal8Bit(path));
    QLabel* size_label = nullptr;
    if (path) {
        size_label = new QLabel(
            QString("%1x%2").arg(decoded.width)
                            .arg(decoded.height));
        size_label->setMinimumWidth(60);
        size_label->setAlignment(Qt::AlignRight
                                 | Qt::AlignVCenter);
        main_window.statusBar()->addPermanentWidget(size_label);
    }
    ImageWidgetGL* gl_widget_ptr = nullptr;

    // Open / Exit / About / toolbar zoom (python actions)
    QObject::connect(ui.actionExit, &QAction::triggered,
                     &app, &QApplication::quit);
    ui.actionExit->setShortcut(QKeySequence::Quit);
    ui.actionOpen->setShortcut(QKeySequence::Open);
    QObject::connect(ui.actionAbout, &QAction::triggered,
        &main_window, [&main_window] {
            QMessageBox::information(&main_window, "About",
                "<H2>PixelSpy Image Viewer</H2>"
                "<p>version " PIXELSPY_VERSION "</p>"
                "<p>git hash: <a href=https://github.com/cmbruns/pixelspy-cpp/tree/"
                PIXELSPY_GIT_HASH ">" PIXELSPY_GIT_HASH "</a></p>"
                "<p><a href='https://github.com/cmbruns/PixelSpyCpp/issues/new/choose'>Report an issue</a></p>"
                "<p><a href='https://github.com/cmbruns/PixelSpyCpp'>Source code</a></p>"
                "<p><b>Maintainer</b>: Christopher Bruns</p>");
        });
    RecentFileList* recent_files = nullptr;
    std::function<void(const QString&)> load_file =
        [&](const QString& file) {
            if (!gl_widget_ptr) return;
            DecodedImage img = load_image_rgb(
                file.toLocal8Bit().constData());
            if (!img.ok) {
                QMessageBox::warning(&main_window, "PixelSpy",
                    "Sorry, could not load " + file);
                return;
            }
            main_window.setWindowFilePath(file);
            QString canon = QFileInfo(file).canonicalFilePath();
            if (!canon.isEmpty()) recent_files->add_file(QDir::toNativeSeparators(canon));
            if (size_label)
                size_label->setText(QString("%1x%2")
                    .arg(img.width).arg(img.height));
            gl_widget_ptr->reset_view();
            gl_widget_ptr->set_image_data(
                std::move(img.pixels), img.width, img.height);
        };
    recent_files = new RecentFileList(
        load_file, "recent_files", ui.menuOpen_Recent);
    if (path) {
        QString canon = QFileInfo(QString::fromLocal8Bit(path))
                            .canonicalFilePath();
        if (!canon.isEmpty()) recent_files->add_file(QDir::toNativeSeparators(canon));
    }
    ui.actionOpen->setEnabled(true);
    QObject::connect(ui.actionOpen, &QAction::triggered,
        &main_window, [&] {
            QString file = QFileDialog::getOpenFileName(
                &main_window, "Open Image", QString(),
                "Images (*.jpg *.jpeg *.png *.bmp *.gif *.webp *.tif *.tiff);;All Files (*)");
            if (!file.isEmpty()) load_file(file);
        });
    ui.actionZoom_In->setShortcuts(
        {QKeySequence(QKeySequence::ZoomIn),
         QKeySequence("Ctrl+=")});
    ui.actionZoom_Out->setShortcut(QKeySequence::ZoomOut);
    QObject::connect(ui.actionZoom_In, &QAction::triggered,
        &main_window, [&] {
            if (gl_widget_ptr) gl_widget_ptr->zoom_relative(1.10);
        });
    QObject::connect(ui.actionZoom_Out, &QAction::triggered,
        &main_window, [&] {
            if (gl_widget_ptr)
                gl_widget_ptr->zoom_relative(1.0 / 1.10);
        });
    // Long press continuous zoom: auto-repeat toolbar buttons
    for (QAction* a : {ui.actionZoom_In, ui.actionZoom_Out}) {
        if (auto* b = qobject_cast<QToolButton*>(
                ui.toolBar->widgetForAction(a)))
            b->setAutoRepeat(true);
    }
    // GL-first (default): window shown only with GL widget in
    // place.  Raster provisional caused whole-window flicker on
    // swap (green flash, window gone, red final; 2027-01-02).
    // PIXELSPY_RASTER_FIRST=1 restores provisional path.
#if !ENABLE_TWO_WINDOW_FIRST_LIGHT
    if (!std::getenv("PIXELSPY_TINY_GL")) {
        auto* gl_widget = new ImageWidgetGL;
        gl_widget_ptr = gl_widget;
        if (path)
            gl_widget->set_image_data(std::move(decoded.pixels),
                decoded.width, decoded.height);
        layout->replaceWidget(raster, gl_widget);
        delete raster;
        QObject::connect(gl_widget, &ImageWidgetGL::hover_pixel,
            &main_window, [&main_window](int px, int py) {
                main_window.statusBar()->showMessage(
                    QString("image pixel = [%1, %2]")
                        .arg(px).arg(py), 2000);
            });
        QObject::connect(gl_widget, &QOpenGLWidget::frameSwapped,
            &main_window, [] { mark("GL first frameSwapped"); },
            Qt::SingleShotConnection);
    }
#endif
    raster->on_first_paint = [&] {
        if (exit_after_first_light) { app.exit(0); return; }
        if (std::getenv("PIXELSPY_TINY_GL")) {
            // 1x1 GL widget in same window; context initializes
            // while raster stays full-size.  Then swap sizes.
            auto* gl2 = new ImageWidgetGL(&main_window);
            gl_widget_ptr = gl2;
            if (path)
                gl2->set_image_data(std::move(decoded.pixels),
                    decoded.width, decoded.height);
            gl2->setGeometry(0, 0, 1, 1);
            gl2->show();
            mark("tiny 1x1 GL widget shown");
            QObject::connect(gl2, &QOpenGLWidget::frameSwapped,
                &main_window, [&, gl2] {
                    mark("tiny GL swapped, promoting to full");
                    layout->replaceWidget(raster, gl2);
                    delete raster;
                    gl2->setGeometry(raster ? gl2->geometry()
                                            : gl2->geometry());
                }, Qt::SingleShotConnection);
            return;
        }
        if (ENABLE_TWO_WINDOW_FIRST_LIGHT) {
            // Second MainWindow with GL, same geometry; hide
            // raster window only after GL frameSwapped.
            auto* win2 = new QMainWindow;
            auto* ui2 = new Ui::MainWindow;
            ui2->setupUi(win2);
            auto* gl2 = new ImageWidgetGL;
            gl_widget_ptr = gl2;
            if (path)
                gl2->set_image_data(std::move(decoded.pixels),
                    decoded.width, decoded.height);
            auto* ph2 = ui2->imageWidgetGL;
            ph2->parentWidget()->layout()->replaceWidget(ph2, gl2);
            delete ph2;
            if (path)
                win2->setWindowFilePath(
                    QString::fromLocal8Bit(path));
            win2->setGeometry(main_window.geometry());
            win2->setWindowState(main_window.windowState());
            ui2->actionOpen->setIcon(win2->style()->standardIcon(
                QStyle::SP_DialogOpenButton));
            ui2->actionSave_As->setIcon(
                win2->style()->standardIcon(
                    QStyle::SP_DialogSaveButton));
            QObject::connect(ui2->actionExit,
                &QAction::triggered, &app, &QApplication::quit);
            QObject::connect(ui2->actionOpen,
                &QAction::triggered, win2, [&, win2] {
                    QString file = QFileDialog::getOpenFileName(
                        win2, "Open Image", QString(),
                        "Images (*.jpg *.jpeg *.png *.bmp *.gif *.webp *.tif *.tiff);;All Files (*)");
                    if (!file.isEmpty()) load_file(file);
                });
            QObject::connect(ui2->actionZoom_In,
                &QAction::triggered, win2, [&] {
                    if (gl_widget_ptr)
                        gl_widget_ptr->zoom_relative(1.10);
                });
            QObject::connect(ui2->actionZoom_Out,
                &QAction::triggered, win2, [&] {
                    if (gl_widget_ptr)
                        gl_widget_ptr->zoom_relative(1.0 / 1.10);
                });
            QObject::connect(gl2, &ImageWidgetGL::hover_pixel,
                win2, [win2](int px, int py) {
                    win2->statusBar()->showMessage(
                        QString("image pixel = [%1, %2]")
                            .arg(px).arg(py), 2000);
                });
            if (path) {
                auto* sl2 = new QLabel(QString("%1x%2")
                    .arg(decoded.width).arg(decoded.height));
                sl2->setMinimumWidth(60);
                sl2->setAlignment(Qt::AlignRight
                                  | Qt::AlignVCenter);
                win2->statusBar()->addPermanentWidget(sl2);
                size_label = sl2;
            }
            new RecentFileList(load_file, "recent_files",
                               ui2->menuOpen_Recent);
            QObject::connect(gl2,
                &QOpenGLWidget::frameSwapped, win2,
                [&main_window, win2] {
                    mark("GL window swapped, hiding raster window");
                    if (main_window.isActiveWindow()) {
                        win2->raise();
                        win2->activateWindow();
                    }
                    QTimer::singleShot(100, &main_window,
                        [&main_window] { main_window.hide(); });
                }, Qt::SingleShotConnection);
            disable_window_animation(win2);
            win2->show();
            main_window.raise();
            mark("GL MainWindow shown (raster still up)");
            return;
        }
        auto* gl_widget = new ImageWidgetGL;
        gl_widget_ptr = gl_widget;
        if (path)
            gl_widget->set_image_data(std::move(decoded.pixels),
                decoded.width, decoded.height);
        layout->replaceWidget(raster, gl_widget);
        QObject::connect(gl_widget, &ImageWidgetGL::hover_pixel,
            &main_window, [&main_window](int px, int py) {
                main_window.statusBar()->showMessage(
                    QString("image pixel = [%1, %2]")
                        .arg(px).arg(py), 2000);
            });
        // Keep provisional raster as overlay until GL first
        // frame swaps: no whole-window flicker.
        raster->setParent(gl_widget->parentWidget());
        raster->setGeometry(gl_widget->geometry());
        raster->raise();
        raster->show();
        QObject::connect(gl_widget, &QOpenGLWidget::frameSwapped,
            raster, [raster] { raster->deleteLater(); },
            Qt::SingleShotConnection);
        mark("GL widget swapped in, interactable");
    };
    if (path) {
        // Initial window shape rules (negotiable):
        // - image fits exactly in one dimension of image area
        // - image area >= 150x150, <= 90% of screen
        // - image area aspect ratio in [1.1, 1.5]
        // - 100% zoom if rules allow
        QRect avail = QGuiApplication::primaryScreen()
                          ->availableGeometry();
        int chrome_h = ui.menubar->sizeHint().height()
                     + ui.toolBar->sizeHint().height()
                     + ui.statusbar->sizeHint().height();
        double max_w = avail.width() * 0.9;
        double max_h = (avail.height() - chrome_h) * 0.9;
        // Start at 100%, adjust area aspect into [1.1, 1.5] by
        // widening/heightening (extra space is background).
        double area_w = decoded.width;
        double area_h = decoded.height;
        if (area_w / area_h < 1.1) area_w = area_h * 1.1;
        if (area_w / area_h > 1.5) area_h = area_w / 1.5;
        // Scale area down to fit 90% screen, preserving aspect.
        double fit = std::min({1.0, max_w / area_w,
                               max_h / area_h});
        area_w *= fit; area_h *= fit;
        // Minimum 150, preserving aspect where possible.
        if (area_w < 150) { area_h *= 150 / area_w; area_w = 150; }
        if (area_h < 150) { area_w *= 150 / area_h; area_h = 150; }
        if (area_w / area_h > 1.5) area_w = area_h * 1.5;
        if (area_w / area_h < 1.1) area_h = area_w / 1.1;
        main_window.resize(int(area_w),
                           int(area_h) + chrome_h);
        char buf[160];
        std::snprintf(buf, sizeof(buf),
            "window %dx%d area %.0fx%.0f aspect %.2f fit %.3f",
            main_window.width(), main_window.height(),
            area_w, area_h, area_w / area_h, fit);
        mark(buf);
    }
    main_window.show();
    mark("MainWindow shown");
    return app.exec();
}
