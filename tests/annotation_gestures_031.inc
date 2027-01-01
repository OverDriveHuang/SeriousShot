// Exercise real QWidget routing and the committed annotation model. None of
// these tests use a capture surface, the system input method or a global key.
void test_gestures_031() {
  const auto mouse = [](QWidget& widget, QEvent::Type type, QPointF p,
                        Qt::KeyboardModifiers modifiers = {}) {
    QMouseEvent event(type, p, widget.mapTo(widget.window(), p), widget.mapToGlobal(p),
                      type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                      type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, modifiers);
    QApplication::sendEvent(&widget, &event);
  };
  const auto drag = [&](OverlayEditorWidget& w, QPointF p, QPointF q,
                        Qt::KeyboardModifiers down = {}, Qt::KeyboardModifiers up = {}) {
    mouse(w, QEvent::MouseButtonPress, p, down);
    mouse(w, QEvent::MouseButtonRelease, q, up);
  };
  const auto click = [&](OverlayEditorWidget& w, QPointF p) { drag(w, p, p); };
  for (const auto key : {Qt::Key_1, Qt::Key_2, Qt::Key_3, Qt::Key_4}) {
    Fixture fixture;
    auto& w = fixture.widget;
    shortcut(w, key);
    const bool line = key == Qt::Key_3 || key == Qt::Key_4;
    click(w, {140, 140});
    drag(w, {140, 140}, line ? QPointF(145.99, 140) : QPointF(143.99, 148));
    HDRSHOT_CHECK(w.annotations().objects.empty() && !w.annotations().undo_available);
    drag(w, {140, 140}, line ? QPointF(146, 140) : QPointF(144, 144));
    HDRSHOT_CHECK(w.annotations().objects.size() == 1);
    const auto id = w.annotations().objects.front().id;
    const QPointF centre = line ? QPointF(143, 140) : QPointF(142, 142);
    send_move(w, centre);
    HDRSHOT_CHECK(w.cursor().shape() == Qt::SizeAllCursor);
    drag(w, centre, centre + QPointF(4, 0));
    HDRSHOT_CHECK(w.annotations().objects.front().bounds.x == 144);
    HDRSHOT_CHECK(w.annotations().objects.front().bounds.width == (line ? 6 : 4));
    click(w, {700, 100});
    HDRSHOT_CHECK(!w.annotations().selected_object_id);
    drag(w, centre + QPointF(4, 0), centre + QPointF(7.99, 0));
    HDRSHOT_CHECK(w.annotations().selected_object_id == id);
    HDRSHOT_CHECK(w.annotations().objects.front().bounds.x == 144);
    HDRSHOT_CHECK(fixture.button("deleteSelectedAnnotation")->isVisible());
    fixture.button("deleteSelectedAnnotation")->click();
    HDRSHOT_CHECK(w.annotations().objects.empty());
    fixture.button("actionUndo")->click();
    HDRSHOT_CHECK(w.annotations().objects.front().id == id);
    click(w, {700, 100});
    HDRSHOT_CHECK(w.annotations().redo_available);
    fixture.button("actionRedo")->click();
    HDRSHOT_CHECK(w.annotations().objects.empty());
  }
  {
    Fixture fixture;
    auto& w = fixture.widget;
    shortcut(w, Qt::Key_2);
    send_drag(w, {100, 100}, {300, 300});
    const auto circle = w.annotations().objects.front();
    shortcut(w, Qt::Key_4);
    send_move(w, {101, 101});
    HDRSHOT_CHECK(w.cursor().shape() == Qt::CrossCursor);
    send_move(w, {200, 200});
    HDRSHOT_CHECK(w.cursor().shape() == Qt::SizeAllCursor);
    mouse(w, QEvent::MouseMove, {200, 200}, Qt::AltModifier);
    HDRSHOT_CHECK(w.cursor().shape() == Qt::CrossCursor);
    drag(w, {200, 200}, {250, 250}, {}, Qt::AltModifier);
    HDRSHOT_CHECK(w.annotations().objects.size() == 1);
    HDRSHOT_CHECK(w.annotations().objects.front().bounds == (PixelRect{150, 150, 200, 200}));
    HDRSHOT_CHECK(w.annotations().selected_object_id == circle.id && fixture.button("toolArrow")->isChecked());
    fixture.button("actionUndo")->click();
    HDRSHOT_CHECK(w.annotations().objects.front() == circle);
    drag(w, {200, 200}, {203, 200}, Qt::AltModifier);
    HDRSHOT_CHECK(w.annotations().redo_available);
    drag(w, {200, 200}, {265, 200}, Qt::AltModifier);
    HDRSHOT_CHECK(w.annotations().objects.size() == 2 && w.annotations().objects.front() == circle);
    HDRSHOT_CHECK(w.annotations().objects.back().arrow_geometry == (ArrowGeometry{{200, 200}, {265, 200}}));
    const auto arrow = w.annotations().objects.back().id;
    drag(w, {265, 200}, {281, 198});
    HDRSHOT_CHECK(w.annotations().objects.back().arrow_geometry == (ArrowGeometry{{200, 200}, {281, 198}}));
    drag(w, {281, 198}, {380, 360}, Qt::AltModifier);
    HDRSHOT_CHECK(w.annotations().objects.size() == 3 && w.annotations().objects[1].id == arrow);
    fixture.button("actionUndo")->click();
    // A newer hollow ellipse must not intercept the older arrow's shaft.
    shortcut(w, Qt::Key_2);
    drag(w, {160, 160}, {320, 280}, Qt::AltModifier);
    click(w, {240, 199});
    HDRSHOT_CHECK(w.annotations().selected_object_id == arrow);
    click(w, {195, 230});
    HDRSHOT_CHECK(w.annotations().selected_object_id == w.annotations().objects.back().id);
  }
  {
    Fixture fixture;
    auto& w = fixture.widget;
    w.set_annotation_preview_coalescing(true);
    std::vector<UiCommand> actions;
    int history{};
    w.set_action_requested([&](UiCommand action) { actions.push_back(action); });
    w.set_history_requested([&](bool) { ++history; });
    shortcut(w, Qt::Key_1);
    drag(w, {120, 100}, {330, 210});
    const auto before = w.annotations();
    for (auto type : {QEvent::UngrabMouse, QEvent::WindowDeactivate, QEvent::KeyPress}) {
      mouse(w, QEvent::MouseButtonPress, {210, 150});
      HDRSHOT_CHECK(w.annotation_gesture_active());
      shortcut(w, Qt::Key_6);
      shortcut(w, Qt::Key_Return);
      mouse(w, QEvent::MouseMove, {250, 150});
      shortcut(w, Qt::Key_S, Qt::ControlModifier);
      shortcut(w, Qt::Key_R);
      HDRSHOT_CHECK(history == 0 && actions.empty() && fixture.button("toolRectangle")->isChecked());
      if (type == QEvent::KeyPress) shortcut(w, Qt::Key_Escape);
      else {
        QEvent interrupt(type);
        QApplication::sendEvent(&w, &interrupt);
      }
      mouse(w, QEvent::MouseButtonRelease, {280, 150});
      QApplication::processEvents();
      HDRSHOT_CHECK(!w.annotation_gesture_active() && w.annotations() == before && actions.empty());
    }
    mouse(w, QEvent::MouseButtonPress, {650, 220});
    mouse(w, QEvent::MouseMove, {690, 220});
    mouse(w, QEvent::MouseButtonRelease, {650, 220});
    HDRSHOT_CHECK(w.annotations() == before);
    mouse(w, QEvent::MouseButtonDblClick, {650, 220});
    mouse(w, QEvent::MouseButtonRelease, {700, 280});
    HDRSHOT_CHECK(w.annotations().objects.size() == 2 && actions.empty());
    click(w, {810, 220});
    mouse(w, QEvent::MouseButtonDblClick, {810, 220});
    HDRSHOT_CHECK(actions.empty());
    mouse(w, QEvent::MouseButtonRelease, {810, 220});
    HDRSHOT_CHECK(actions == std::vector<UiCommand>{UiCommand::copy_and_close});
  }
  {
    Fixture fixture;
    auto& w = fixture.widget;
    const auto input = [&] { return w.findChild<QLineEdit*>("annotationTextEditor"); };
    shortcut(w, Qt::Key_1);
    drag(w, {60, 60}, {420, 250});
    shortcut(w, Qt::Key_5);
    drag(w, {120, 100}, {300, 160});
    HDRSHOT_CHECK(input());
    input()->setText("test");
    confirm_text(*input());
    const auto text = w.annotations().objects.back();
    shortcut(w, Qt::Key_3);
    click(w, {200, 130});
    HDRSHOT_CHECK(!input() && w.annotations().selected_object_id == text.id);
    mouse(w, QEvent::MouseButtonDblClick, {200, 130});
    HDRSHOT_CHECK(!input());
    mouse(w, QEvent::MouseButtonRelease, {200, 130});
    HDRSHOT_CHECK(input() && input()->text() == "test");
    drag(w, {610, 200}, {670, 300});
    HDRSHOT_CHECK(!input() && w.annotations().objects.size() == 2);
    mouse(w, QEvent::MouseButtonDblClick, {610, 200});
    mouse(w, QEvent::MouseButtonRelease, {670, 300});
    HDRSHOT_CHECK(w.annotations().objects.size() == 2);
    shortcut(w, Qt::Key_5);
    drag(w, {200, 130}, {220, 150});
    HDRSHOT_CHECK(!input() && w.annotations().objects.back().bounds == (PixelRect{140, 120, 180, 60}));
    drag(w, {323, 150}, {333, 150});
    HDRSHOT_CHECK(w.annotations().objects.back().bounds == (PixelRect{140, 120, 190, 60}));
    HDRSHOT_CHECK(w.annotations().objects.back().style == text.style);
    drag(w, {200, 130}, {330, 180}, Qt::AltModifier);
    HDRSHOT_CHECK(input() && input()->text().isEmpty() && w.annotations().objects.size() == 2);
    input()->setText("overlap");
    confirm_text(*input());
    HDRSHOT_CHECK(w.annotations().objects.size() == 3 && w.annotations().objects.back().text == "overlap");
  }
  {
    Fixture fixture;
    auto& w = fixture.widget;
    shortcut(w, Qt::Key_2);
    drag(w, {300, 180}, {500, 300});
    shortcut(w, Qt::Key_A);
    drag(w, {515, 240}, {400, 355});
    HDRSHOT_CHECK(std::abs(w.annotations().objects.front().transform.rotation_radians -
                           std::numbers::pi / 2) < 1e-7);
    shortcut(w, Qt::Key_4);
    send_move(w, {450, 150}); // Empty corner of the rotated ellipse.
    HDRSHOT_CHECK(w.cursor().shape() == Qt::CrossCursor);
    click(w, {400, 150});
    HDRSHOT_CHECK(w.annotations().selected_object_id == w.annotations().objects.front().id);
    drag(w, {400, 137}, {400, 121}); // Visible, rotated west handle.
    HDRSHOT_CHECK(w.annotations().objects.front().bounds.width == 216);
    HDRSHOT_CHECK(w.annotations().objects.front().bounds.height == 120);
    click(w, {750, 200});
    auto* sizes = w.findChild<QComboBox*>();
    HDRSHOT_CHECK(sizes);
    sizes->setCurrentIndex(sizes->findData(6));
    fixture.button("COLOR25C06D")->click();
    drag(w, {200, 420}, {550, 420});
    click(w, {750, 200});
    drag(w, {529, 432}, {539, 412}); // Only the lower wing is within reach.
    HDRSHOT_CHECK(w.annotations().objects.back().arrow_geometry == (ArrowGeometry{{210, 400}, {560, 400}}));
    click(w, {400, 200});
    drag(w, {650, 270}, {830, 330});
    HDRSHOT_CHECK(std::get<ShapeStyle>(w.annotations().objects.back().style) == (ShapeStyle{0x25C06D, 6}));
  }
  {
    Fixture fixture;
    auto& w = fixture.widget;
    shortcut(w, Qt::Key_6);
    mouse(w, QEvent::MouseButtonPress, {100, 100});
    mouse(w, QEvent::MouseMove, {250, 100});
    mouse(w, QEvent::MouseButtonRelease, {250, 280});
    const auto original = w.annotations().objects.front();
    shortcut(w, Qt::Key_1);
    send_move(w, {140, 220});
    HDRSHOT_CHECK(w.cursor().shape() == Qt::CrossCursor);
    drag(w, {200, 100}, {240, 110});
    const auto moved = w.annotations().objects.front();
    HDRSHOT_CHECK(w.annotations().objects.size() == 1 && moved.id == original.id);
    HDRSHOT_CHECK(moved.brush_geometry->origin_x == original.brush_geometry->origin_x + 40);
    HDRSHOT_CHECK(moved.brush_geometry->origin_y == original.brush_geometry->origin_y + 10);
    HDRSHOT_CHECK(moved.brush_geometry->path == original.brush_geometry->path);
    fixture.button("actionUndo")->click();
    HDRSHOT_CHECK(w.annotations().objects.front() == original);
  }
  for (bool drift : {false, true})
  for (const auto second : {QEvent::MouseButtonDblClick, QEvent::MouseButtonPress}) {
    // The upper edge forces the delete button to appear over the first
    // text click. Changing receivers can lose the native double-click flag.
    Fixture fixture;
    auto& w = fixture.widget;
    shortcut(w, Qt::Key_5);
    drag(w, {120, 8}, {300, 70});
    auto* field = w.findChild<QLineEdit*>("annotationTextEditor");
    HDRSHOT_CHECK(field);
    field->setText("near edge");
    confirm_text(*field);
    shortcut(w, Qt::Key_1);
    const QPointF press{drift ? 285. : 294., 30.};
    click(w, press);
    auto* remove = fixture.button("deleteSelectedAnnotation");
    HDRSHOT_CHECK(remove->isVisible() && remove->geometry().contains(press.toPoint()) == !drift);
    const QPointF next = drift ? QPointF(287, 30) : press;
    HDRSHOT_CHECK(remove->geometry().contains(next.toPoint()));
    const auto child_point = remove->mapFrom(&w, next);
    mouse(*remove, second, child_point);
    HDRSHOT_CHECK(!remove->isDown() && w.annotation_gesture_active());
    mouse(*remove, QEvent::MouseButtonRelease, child_point);
    field = w.findChild<QLineEdit*>("annotationTextEditor");
    HDRSHOT_CHECK(field && field->text() == "near edge" && w.annotations().objects.size() == 1);
    confirm_text(*field);
    if (second == QEvent::MouseButtonPress) {
      // The same reveal must not disable an intentional click on the other
      // side of the button, even within the system double-click interval.
      click(w, {730, 260});
      click(w, press);
      HDRSHOT_CHECK(remove->isVisible() && remove->isEnabled());
      mouse(*remove, QEvent::MouseButtonPress, {21, 14});
      HDRSHOT_CHECK(remove->isDown() && !w.annotation_gesture_active());
      mouse(*remove, QEvent::MouseButtonRelease, {21, 14});
      HDRSHOT_CHECK(w.annotations().objects.empty());
      continue;
    }
    const auto original = w.annotations();
    mouse(w, QEvent::MouseButtonPress, {200, 35});
    mouse(w, QEvent::MouseMove, {230, 90});
    fixture.text_rasterizer.fail = true;
    mouse(w, QEvent::MouseButtonRelease, {260, 110});
    HDRSHOT_CHECK(w.annotations() == original && !w.annotation_gesture_active());
    fixture.text_rasterizer.fail = false;
    drag(w, {200, 35}, {260, 110});
    HDRSHOT_CHECK(w.annotations().objects.front().bounds == (PixelRect{180, 83, 180, 62}));
  }
  {
    // Separate actual text coverage (first 30 px) from its much wider box.
    class SparseText final : public TextRasterizerPort {
     public:
      Result<TextCoverageMask, Error> rasterize(const TextRasterRequest& request) override {
        const auto size = request.mask_size_px;
        std::vector<std::uint8_t> mask(std::size_t(size.width) * std::size_t(size.height));
        for (int y = 0; y < size.height; ++y)
          for (int x = 0; x < std::min(30, size.width); ++x)
            mask[std::size_t(y * size.width + x)] = 255;
        return Result<TextCoverageMask, Error>::success(
            {request.object_id, size, std::move(mask), "sparse-test-font"});
      }
    } raster;
    TestInputPlatformAdapter input;
    OverlayEditorWidget w({1000, 600}, 1., &raster, "", input, {1, {0, 0, 1000, 600}});
    w.resize(1000, 600);
    w.show();
    QApplication::processEvents();
    shortcut(w, Qt::Key_3);
    drag(w, {60, 140}, {550, 140});
    shortcut(w, Qt::Key_5);
    drag(w, {100, 100}, {420, 180});
    auto* field = w.findChild<QLineEdit*>("annotationTextEditor");
    HDRSHOT_CHECK(field);
    field->setText("x");
    confirm_text(*field);
    shortcut(w, Qt::Key_1);
    click(w, {110, 140});
    HDRSHOT_CHECK(w.annotations().selected_object_id == w.annotations().objects[1].id);
    click(w, {250, 140});
    HDRSHOT_CHECK(w.annotations().selected_object_id == w.annotations().objects[0].id);
    click(w, {250, 120});
    HDRSHOT_CHECK(w.annotations().selected_object_id == w.annotations().objects[1].id);
  }
}
