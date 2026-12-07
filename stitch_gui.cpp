/* ======================================================================
 *  stitch_gui.cpp -- Qt front end for the `stitch` command-line tool.
 *
 *  Design rules (so this keeps building for many years):
 *   - The GUI contains NO image processing.  It starts the `stitch`
 *     program (stitch.c) as a subprocess, passes it the file list, and
 *     reads its documented --machine status lines.  If Qt ever becomes
 *     inconvenient, the command-line tool still works on its own.
 *   - Only plain Qt Widgets APIs that exist in both Qt 5.15 and Qt 6.
 *   - No Q_OBJECT and no signals/slots declarations, so no moc step is
 *     needed: connections are lambdas.
 *
 *  Build: see CMakeLists.txt / README.md.  Works on Linux and Windows
 *  (stitch.exe must sit next to stitch-gui.exe, or be on PATH).
 * ====================================================================== */
#include <QtGlobal>
#include <QApplication>
#include <QMainWindow>
#include <QWidget>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPushButton>
#include <QDoubleSpinBox>
#include <QLabel>
#include <QProgressBar>
#include <QPlainTextEdit>
#include <QSplitter>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFileDialog>
#include <QMessageBox>
#include <QProcess>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QGraphicsView>
#include <QGraphicsScene>
#include <QGraphicsPixmapItem>
#include <QGraphicsTextItem>
#include <QWheelEvent>
#include <QResizeEvent>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QCloseEvent>
#include <QKeyEvent>
#include <QMimeData>
#include <QUrl>
#include <QImage>
#include <QImageReader>
#include <QPixmap>
#include <QIcon>
#include <QPainter>
#include <QFileInfo>
#include <QDir>
#include <QFile>
#include <QStatusBar>
#include <QBrush>
#include <QColor>
#include <QStringList>

/* ---------------------------------------------------------------- preview */
/* Image view: drag to pan, Ctrl+wheel to zoom, stays "fitted" until zoomed. */
class ZoomView : public QGraphicsView {
public:
    bool fit;

    explicit ZoomView(QWidget *parent = nullptr) : QGraphicsView(parent), fit(true)
    {
        setDragMode(QGraphicsView::ScrollHandDrag);
        setTransformationAnchor(QGraphicsView::AnchorUnderMouse);
        setBackgroundBrush(QBrush(QColor(45, 45, 45)));
        setRenderHint(QPainter::SmoothPixmapTransform, true);
    }
    void fitNow()
    {
        fit = true;
        if (scene() && !scene()->sceneRect().isEmpty())
            fitInView(scene()->sceneRect(), Qt::KeepAspectRatio);
    }
    void actualSize()
    {
        fit = false;
        resetTransform();
    }

protected:
    void wheelEvent(QWheelEvent *e) override
    {
        if (e->modifiers() & Qt::ControlModifier) {
            double f = e->angleDelta().y() > 0 ? 1.15 : 1.0 / 1.15;
            fit = false;
            scale(f, f);
            e->accept();
        } else {
            QGraphicsView::wheelEvent(e);
        }
    }
    void resizeEvent(QResizeEvent *e) override
    {
        QGraphicsView::resizeEvent(e);
        if (fit) fitNow();
    }
};

/* ---------------------------------------------------------------- main window */
class MainWindow : public QMainWindow {
public:
    MainWindow()
        : proc_(nullptr), pixItem_(nullptr), cancelled_(false), placed_(0), skipped_(0), outW_(0), outH_(0)
    {
        setWindowTitle("Stitch");
        setAcceptDrops(true);
        resize(1250, 820);

        QWidget *central = new QWidget(this);
        setCentralWidget(central);
        QVBoxLayout *root = new QVBoxLayout(central);

        /* top bar */
        QHBoxLayout *bar = new QHBoxLayout();
        addBtn_ = new QPushButton("Add images...");
        removeBtn_ = new QPushButton("Remove selected");
        clearBtn_ = new QPushButton("Clear");
        QLabel *thrLabel = new QLabel("Match threshold:");
        minNcc_ = new QDoubleSpinBox();
        minNcc_->setRange(0.30, 0.99);
        minNcc_->setSingleStep(0.05);
        minNcc_->setDecimals(2);
        minNcc_->setValue(QSettings().value("minNcc", 0.80).toDouble());
        minNcc_->setToolTip("How similar two screenshots must be in their overlap to be joined.\n"
                            "Lower it (e.g. 0.65) if large parts of the frames are animated;\n"
                            "raise it to be stricter. Unmatched images are skipped.");
        stitchBtn_ = new QPushButton("Stitch");
        stitchBtn_->setDefault(true);
        cancelBtn_ = new QPushButton("Cancel");
        cancelBtn_->setEnabled(false);
        bar->addWidget(addBtn_);
        bar->addWidget(removeBtn_);
        bar->addWidget(clearBtn_);
        bar->addStretch(1);
        bar->addWidget(thrLabel);
        bar->addWidget(minNcc_);
        bar->addSpacing(12);
        bar->addWidget(stitchBtn_);
        bar->addWidget(cancelBtn_);
        root->addLayout(bar);

        /* left: image list */
        list_ = new QListWidget();
        list_->setSelectionMode(QAbstractItemView::ExtendedSelection);
        list_->setIconSize(QSize(128, 72));
        list_->setUniformItemSizes(true);
        list_->setToolTip("Drop image files here. Order does not matter.");

        /* right: preview + buttons */
        QWidget *right = new QWidget();
        QVBoxLayout *rl = new QVBoxLayout(right);
        rl->setContentsMargins(0, 0, 0, 0);
        QHBoxLayout *pbar = new QHBoxLayout();
        fitBtn_ = new QPushButton("Fit");
        actualBtn_ = new QPushButton("100%");
        saveBtn_ = new QPushButton("Save as...");
        saveBtn_->setEnabled(false);
        sizeLabel_ = new QLabel("");
        pbar->addWidget(fitBtn_);
        pbar->addWidget(actualBtn_);
        pbar->addWidget(new QLabel("(Ctrl+wheel zooms, drag pans)"));
        pbar->addStretch(1);
        pbar->addWidget(sizeLabel_);
        pbar->addWidget(saveBtn_);
        rl->addLayout(pbar);
        scene_ = new QGraphicsScene(this);
        view_ = new ZoomView();
        view_->setScene(scene_);
        view_->setAcceptDrops(false);
        view_->viewport()->setAcceptDrops(false);
        rl->addWidget(view_, 1);

        QSplitter *hsplit = new QSplitter(Qt::Horizontal);
        hsplit->addWidget(list_);
        hsplit->addWidget(right);
        hsplit->setStretchFactor(0, 0);
        hsplit->setStretchFactor(1, 1);
        hsplit->setSizes(QList<int>() << 320 << 900);

        /* bottom: log */
        log_ = new QPlainTextEdit();
        log_->setReadOnly(true);
        log_->setMaximumBlockCount(5000);
        log_->setPlaceholderText("stitch output appears here");

        QSplitter *vsplit = new QSplitter(Qt::Vertical);
        vsplit->addWidget(hsplit);
        vsplit->addWidget(log_);
        vsplit->setStretchFactor(0, 1);
        vsplit->setStretchFactor(1, 0);
        vsplit->setSizes(QList<int>() << 650 << 120);
        root->addWidget(vsplit, 1);

        progress_ = new QProgressBar();
        progress_->setRange(0, 1);
        progress_->setValue(0);
        root->addWidget(progress_);
        statusBar()->showMessage("Add two or more screenshots (or drop them on the window), then press Stitch.");

        showPlaceholder();

        /* process */
        proc_ = new QProcess(this);
        proc_->setProcessChannelMode(QProcess::SeparateChannels);
        connect(proc_, &QProcess::readyReadStandardOutput, this, [this]() { onStdout(); });
        connect(proc_, &QProcess::readyReadStandardError, this, [this]() { onStderr(); });
        connect(proc_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                [this](int code, QProcess::ExitStatus st) { onFinished(code, st); });
        connect(proc_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart) {
                setRunning(false);
                QMessageBox::critical(this, "Stitch", "Could not start the stitch program:\n" + exe_);
            }
        });

        connect(addBtn_, &QPushButton::clicked, this, [this]() { addDialog(); });
        connect(removeBtn_, &QPushButton::clicked, this, [this]() { removeSelected(); });
        connect(clearBtn_, &QPushButton::clicked, this, [this]() { list_->clear(); });
        connect(stitchBtn_, &QPushButton::clicked, this, [this]() { startStitch(); });
        connect(cancelBtn_, &QPushButton::clicked, this, [this]() {
            cancelled_ = true;
            proc_->kill();
        });
        connect(fitBtn_, &QPushButton::clicked, this, [this]() { view_->fitNow(); });
        connect(actualBtn_, &QPushButton::clicked, this, [this]() { view_->actualSize(); });
        connect(saveBtn_, &QPushButton::clicked, this, [this]() { saveResult(); });
    }

    /* public: also used for command-line arguments */
    void addFiles(QStringList files)
    {
        files.sort();
        for (int k = 0; k < files.size(); ++k) {
            QFileInfo fi(files[k]);
            if (!fi.isFile()) continue;
            QString path = fi.absoluteFilePath();
            bool dup = false;
            for (int i = 0; i < list_->count(); ++i)
                if (list_->item(i)->data(Qt::UserRole).toString() == path) dup = true;
            if (dup) continue;
            QListWidgetItem *it = new QListWidgetItem(makeIcon(path), fi.fileName());
            it->setData(Qt::UserRole, path);
            it->setData(Qt::UserRole + 1, fi.fileName());
            it->setToolTip(path);
            list_->addItem(it);
        }
        statusBar()->showMessage(QString::number(list_->count()) + " image(s) in the list.");
    }

protected:
    void dragEnterEvent(QDragEnterEvent *e) override
    {
        if (e->mimeData()->hasUrls()) e->acceptProposedAction();
    }
    void dropEvent(QDropEvent *e) override
    {
        QStringList files;
        const QList<QUrl> urls = e->mimeData()->urls();
        for (int i = 0; i < urls.size(); ++i)
            if (urls[i].isLocalFile()) files << urls[i].toLocalFile();
        if (!running()) addFiles(files);
    }
    void keyPressEvent(QKeyEvent *e) override
    {
        if (e->key() == Qt::Key_Delete && !running())
            removeSelected();
        else
            QMainWindow::keyPressEvent(e);
    }
    void closeEvent(QCloseEvent *e) override
    {
        QSettings().setValue("minNcc", minNcc_->value());
        if (running()) {
            proc_->kill();
            proc_->waitForFinished(2000);
        }
        QMainWindow::closeEvent(e);
    }

private:
    /* widgets / state */
    QProcess *proc_;
    QListWidget *list_;
    QPushButton *addBtn_, *removeBtn_, *clearBtn_, *stitchBtn_, *cancelBtn_, *fitBtn_, *actualBtn_, *saveBtn_;
    QDoubleSpinBox *minNcc_;
    QLabel *sizeLabel_;
    QProgressBar *progress_;
    QPlainTextEdit *log_;
    QGraphicsScene *scene_;
    ZoomView *view_;
    QGraphicsPixmapItem *pixItem_;
    QTemporaryDir tmp_;
    QString exe_, resultPath_;
    QByteArray outBuf_, errBuf_;
    bool cancelled_;
    int placed_, skipped_, outW_, outH_;

    bool running() const { return proc_ && proc_->state() != QProcess::NotRunning; }

    void setRunning(bool r)
    {
        addBtn_->setEnabled(!r);
        removeBtn_->setEnabled(!r);
        clearBtn_->setEnabled(!r);
        stitchBtn_->setEnabled(!r);
        minNcc_->setEnabled(!r);
        cancelBtn_->setEnabled(r);
    }

    void showPlaceholder()
    {
        pixItem_ = nullptr;
        scene_->clear();
        QGraphicsTextItem *t = scene_->addText("The stitched image will appear here.");
        t->setDefaultTextColor(QColor(200, 200, 200));
        scene_->setSceneRect(t->boundingRect());
        view_->actualSize();
    }

    static QIcon makeIcon(const QString &path)
    {
        QImageReader r(path);
        r.setAutoTransform(true);
        QSize s = r.size();
        if (s.isValid()) {
            s.scale(160, 90, Qt::KeepAspectRatio);
            r.setScaledSize(s);
        }
        QImage img = r.read();
        if (img.isNull()) return QIcon();
        return QIcon(QPixmap::fromImage(img));
    }

    void addDialog()
    {
        QSettings st;
        QString dir = st.value("lastDir", QDir::homePath()).toString();
        QStringList f = QFileDialog::getOpenFileNames(this, "Add screenshots", dir,
                                                      "Images (*.jpg *.jpeg *.png *.ppm);;All files (*)");
        if (f.isEmpty()) return;
        st.setValue("lastDir", QFileInfo(f[0]).absolutePath());
        addFiles(f);
    }

    void removeSelected()
    {
        const QList<QListWidgetItem *> sel = list_->selectedItems();
        for (int i = 0; i < sel.size(); ++i) delete sel[i];
        statusBar()->showMessage(QString::number(list_->count()) + " image(s) in the list.");
    }

    /* find the stitch executable: saved setting, next to this program, then PATH */
    QString findStitch()
    {
        QSettings st;
        QString saved = st.value("stitchPath").toString();
        if (!saved.isEmpty() && QFileInfo(saved).isExecutable()) return saved;
#ifdef Q_OS_WIN
        const QString name = "stitch.exe";
#else
        const QString name = "stitch";
#endif
        QString p = QCoreApplication::applicationDirPath() + "/" + name;
        if (QFileInfo(p).isExecutable()) return p;
        p = QStandardPaths::findExecutable("stitch");
        if (!p.isEmpty()) return p;
        return QString();
    }

    QListWidgetItem *itemForPath(const QString &nativePath)
    {
        for (int i = 0; i < list_->count(); ++i)
            if (QDir::toNativeSeparators(list_->item(i)->data(Qt::UserRole).toString()) == nativePath)
                return list_->item(i);
        return nullptr;
    }

    void startStitch()
    {
        if (running()) return;
        if (list_->count() < 2) {
            QMessageBox::information(this, "Stitch", "Add at least two images first.");
            return;
        }
        if (!tmp_.isValid()) {
            QMessageBox::critical(this, "Stitch", "Cannot create a temporary folder.");
            return;
        }
        exe_ = findStitch();
        if (exe_.isEmpty()) {
            QMessageBox::information(this, "Stitch",
                                     "The 'stitch' program was not found next to this application or on your PATH.\n"
                                     "Please locate it.");
            exe_ = QFileDialog::getOpenFileName(this, "Locate the stitch program");
            if (exe_.isEmpty()) return;
            QSettings().setValue("stitchPath", exe_);
        }
        /* reset per-image marks */
        for (int i = 0; i < list_->count(); ++i) {
            QListWidgetItem *it = list_->item(i);
            it->setText(it->data(Qt::UserRole + 1).toString());
            it->setForeground(QBrush());
        }
        resultPath_ = tmp_.filePath("stitched.png");
        QFile::remove(resultPath_);
        QStringList args;
        args << "--machine" << "--min-ncc" << QString::number(minNcc_->value(), 'f', 2) << "-o"
             << QDir::toNativeSeparators(resultPath_);
        for (int i = 0; i < list_->count(); ++i)
            args << QDir::toNativeSeparators(list_->item(i)->data(Qt::UserRole).toString());

        outBuf_.clear();
        errBuf_.clear();
        log_->clear();
        cancelled_ = false;
        placed_ = skipped_ = 0;
        progress_->setRange(0, 0); /* busy while images load */
        statusBar()->showMessage("Stitching...");
        setRunning(true);
        proc_->start(exe_, args);
    }

    void onStderr()
    {
        errBuf_ += proc_->readAllStandardError();
        QString txt = QString::fromUtf8(errBuf_.constData(), errBuf_.size());
        errBuf_.clear();
        txt.remove(QLatin1Char('\r')); /* Windows console text mode writes CR LF */
        while (txt.endsWith(QLatin1Char('\n'))) txt.chop(1);
        if (!txt.isEmpty()) log_->appendPlainText(txt);
    }

    void onStdout()
    {
        outBuf_ += proc_->readAllStandardOutput();
        int nl;
        while ((nl = outBuf_.indexOf('\n')) >= 0) {
            QString line = QString::fromUtf8(outBuf_.left(nl).constData(), nl);
            outBuf_.remove(0, nl + 1);
            if (line.endsWith(QLatin1Char('\r'))) line.chop(1);
            handleLine(line);
        }
    }

    void handleLine(const QString &line)
    {
        const QStringList f = line.split(QLatin1Char('\t'));
        if (f.isEmpty()) return;
        if (f[0] == "PROGRESS" && f.size() >= 3) {
            int total = f[2].toInt();
            if (total > 0) {
                progress_->setRange(0, total);
                progress_->setValue(f[1].toInt());
            }
        } else if (f[0] == "PLACED" && f.size() >= 4) {
            QListWidgetItem *it = itemForPath(f[1]);
            ++placed_;
            if (it) {
                it->setText(it->data(Qt::UserRole + 1).toString() + "\nplaced at (" + f[2] + ", " + f[3] + ")");
                it->setForeground(QBrush());
            }
        } else if (f[0] == "SKIPPED" && f.size() >= 2) {
            QListWidgetItem *it = itemForPath(f[1]);
            ++skipped_;
            if (it) {
                it->setText(it->data(Qt::UserRole + 1).toString() + "\nSKIPPED - no overlap found");
                it->setForeground(QBrush(QColor(200, 40, 40)));
            }
        } else if (f[0] == "FAILED" && f.size() >= 2) {
            QListWidgetItem *it = itemForPath(f[1]);
            if (it) {
                it->setText(it->data(Qt::UserRole + 1).toString() + "\nCOULD NOT READ");
                it->setForeground(QBrush(QColor(200, 40, 40)));
            }
        } else if (f[0] == "OUTPUT" && f.size() >= 4) {
            outW_ = f[2].toInt();
            outH_ = f[3].toInt();
        }
    }

    void onFinished(int code, QProcess::ExitStatus st)
    {
        onStdout(); /* flush anything left */
        onStderr();
        setRunning(false);
        progress_->setRange(0, 1);
        progress_->setValue(st == QProcess::NormalExit && code == 0 ? 1 : 0);
        if (cancelled_) {
            statusBar()->showMessage("Cancelled.");
            return;
        }
        if (st != QProcess::NormalExit || code != 0) {
            statusBar()->showMessage("Stitching failed - see the log below.");
            QMessageBox::warning(this, "Stitch", "Stitching failed. The log at the bottom of the window shows why.");
            return;
        }
        if (!loadResult()) return;
        QString msg = QString("Done: %1 image(s) joined into %2 x %3 pixels").arg(placed_).arg(outW_).arg(outH_);
        if (skipped_ > 0) msg += QString(", %1 skipped (red in the list)").arg(skipped_);
        statusBar()->showMessage(msg + ".");
    }

    bool loadResult()
    {
        QImageReader r(resultPath_);
        QImage img = r.read();
        if (img.isNull()) {
            QMessageBox::warning(this, "Stitch", "The result could not be displayed:\n" + r.errorString());
            return false;
        }
        pixItem_ = nullptr;
        scene_->clear();
        pixItem_ = scene_->addPixmap(QPixmap::fromImage(img));
        scene_->setSceneRect(pixItem_->boundingRect());
        view_->fitNow();
        sizeLabel_->setText(QString("%1 x %2 px").arg(img.width()).arg(img.height()));
        saveBtn_->setEnabled(true);
        return true;
    }

    void saveResult()
    {
        if (!QFileInfo(resultPath_).isFile()) return;
        QSettings st;
        QString dir = st.value("lastSaveDir", QDir::homePath()).toString();
        QString selected;
        QString fn = QFileDialog::getSaveFileName(this, "Save stitched image", dir + "/stitched.png",
                                                  "PNG image (*.png);;JPEG image (*.jpg *.jpeg)", &selected);
        if (fn.isEmpty()) return;
        st.setValue("lastSaveDir", QFileInfo(fn).absolutePath());
        const QString lower = fn.toLower();
        bool ok;
        if (lower.endsWith(".jpg") || lower.endsWith(".jpeg")) {
            QImage img(resultPath_);
            ok = !img.isNull() && img.save(fn, "JPEG", 95);
        } else {
            if (!lower.endsWith(".png")) fn += ".png";
            QFile::remove(fn);
            ok = QFile::copy(resultPath_, fn); /* PNG is already the lossless result: just copy it */
        }
        if (ok)
            statusBar()->showMessage("Saved " + QDir::toNativeSeparators(fn));
        else
            QMessageBox::warning(this, "Stitch", "Could not write:\n" + fn);
    }
};

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName("stitch");
    QCoreApplication::setApplicationName("stitch-gui");
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QImageReader::setAllocationLimit(0); /* long mosaics exceed Qt 6's default 256 MB image limit */
#endif
    MainWindow w;
    w.show();
    QStringList args = app.arguments();
    args.removeFirst();
    if (!args.isEmpty()) w.addFiles(args);
    return app.exec();
}
