// Included by overlay_editor_widget_tests.cpp. These events exercise Qt's
// editor boundary only. Real candidate selection needs the platform tests.
void test_text_fit_031(TextRasterizerPort& rasterizer) {
  TestInputPlatformAdapter platform;
  const auto repeated = QStringLiteral("中").repeated(12);
  for (const double scale : {1., 1.25, 1.5, 2.}) {
    const auto px = [scale](int dip) { return int(std::lround(dip * scale)); };
    const PixelSize capture{px(1000), px(600)};
    const PixelRect selection{px(100), px(100), px(120), px(100)};
    OverlayEditorWidget canvas(capture, scale, &rasterizer, "", platform, {1, selection});
    canvas.resize(1000, 600);
    canvas.show();
    QApplication::processEvents();
    const auto button = [&](const char* name) { return canvas.findChild<QToolButton*>(name); };
    const auto line = [&] { return canvas.findChild<QLineEdit*>("annotationTextEditor"); };
    auto* sizes = canvas.findChild<QComboBox*>();
    int copies{};
    canvas.set_action_requested([&](UiCommand command) {
      HDRSHOT_CHECK(command == UiCommand::copy_and_close);
      ++copies;
    });
    button("toolText")->click();
    send_drag(canvas, {120, 120}, {120, 120});
    HDRSHOT_CHECK(line() && sizes->currentData().toInt() == 20);
    auto* draft = line();
    draft->setText(repeated);
    const auto too_wide = rasterizer.measure({repeated.toStdString(), 20, scale});
    HDRSHOT_CHECK(too_wide && too_wide.value().minimum_mask_size_px.width > selection.width);
    const auto original_plan = canvas.annotation_render_plan();
    button("actionCopy")->click();
    HDRSHOT_CHECK(copies == 0 && line() == draft && draft->text() == repeated);
    HDRSHOT_CHECK(canvas.annotations().objects.empty() && !canvas.annotations().undo_available);
    HDRSHOT_CHECK(canvas.annotation_render_plan() == original_plan);
    const auto* status = canvas.findChild<QLabel*>("exportStatus");
    HDRSHOT_CHECK(status->isVisible() && status->text() == QStringLiteral("选区放不下全部文字，请缩短文字或调小字号。"));
    draft->setText(repeated.left(4));
    button("actionCopy")->click();
    HDRSHOT_CHECK(copies == 1 && !line() && canvas.annotations().objects.size() == 1);
    const auto committed = canvas.annotations();
    const auto committed_plan = canvas.annotation_render_plan();
    const auto enlarged = rasterizer.measure({repeated.left(4).toStdString(), 48, scale});
    HDRSHOT_CHECK(enlarged && enlarged.value().minimum_mask_size_px.width > selection.width);
    sizes->setCurrentIndex(sizes->findData(48));
    HDRSHOT_CHECK(canvas.annotations() == committed && canvas.annotation_render_plan() == committed_plan);
    HDRSHOT_CHECK(sizes->currentData().toInt() == 20);
    send_drag(canvas, {155, 140}, {155, 140});
    HDRSHOT_CHECK(line());
    line()->setText(repeated);
    button("toolArrow")->click();
    HDRSHOT_CHECK(line() && line()->text() == repeated && button("toolText")->isChecked());
    HDRSHOT_CHECK(canvas.annotations() == committed && canvas.annotation_render_plan() == committed_plan);
    shortcut(*line(), Qt::Key_Escape);
    send_drag(canvas, {219, 140}, {166, 140});
    const auto resized = canvas.annotations().objects.front();
    const auto needed = rasterizer.measure({resized.text, 20, scale});
    HDRSHOT_CHECK(needed && resized.bounds.width >= needed.value().minimum_mask_size_px.width);
    HDRSHOT_CHECK(resized.bounds.width < selection.width && resized.style == committed.objects.front().style);

    // A single missing pixel vertically must fail. An exact mask is valid
    // even without the editor's 80 DIP width or its preferred padding.
    const auto short_text = repeated.left(2);
    const auto metric = rasterizer.measure({short_text.toStdString(), 20, scale});
    HDRSHOT_CHECK(metric.has_value());
    const auto exact = metric.value().minimum_mask_size_px;
    HDRSHOT_CHECK(exact.width < px(80) && exact.height > px(10));
    for (int missing : {0, 1}) {
      const PixelRect region{px(100), px(100), exact.width, exact.height - missing};
      OverlayEditorWidget tiny(capture, scale, &rasterizer, "", platform, {1, region});
      tiny.resize(1000, 600);
      tiny.show();
      QApplication::processEvents();
      tiny.findChild<QToolButton*>("toolText")->click();
      send_drag(tiny, {106, 106}, {106, 106});
      auto* field = tiny.findChild<QLineEdit*>("annotationTextEditor");
      HDRSHOT_CHECK(field);
      field->setText(short_text);
      confirm_text(*field);
      if (missing) {
        HDRSHOT_CHECK(tiny.editing_text() && tiny.annotations().objects.empty());
        HDRSHOT_CHECK(field->text() == short_text);
        auto* combo = tiny.findChild<QComboBox*>();
        combo->setCurrentIndex(combo->findData(12));
        confirm_text(*field);
      }
      HDRSHOT_CHECK(!tiny.editing_text() && tiny.annotations().objects.size() == 1);
      HDRSHOT_CHECK(tiny.annotations().objects.front().bounds == region);
    }
  }
}

void test_text_031() {
  FreeTypeTextRasterizerPort rasterizer(HDRSHOT_TEST_FONT_PATH, annotation_font::identity);
  test_text_fit_031(rasterizer);
  const auto pointer = [](QWidget* target, QEvent::Type type, QPointF point) {
    QMouseEvent event(type, point, point, target->mapToGlobal(point),
                      type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                      type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,
                      Qt::NoModifier);
    QApplication::sendEvent(target, &event);
  };
  const auto ime = [](QLineEdit* input, const QString& preedit, const QString& commit = {}) {
    QInputMethodEvent event(preedit, {});
    if (!commit.isEmpty()) event.setCommitString(commit);
    QApplication::sendEvent(input, &event);
  };
  const auto claim = [](QLineEdit* input, Qt::Key key, Qt::KeyboardModifiers mods = {}) {
    QKeyEvent event(QEvent::ShortcutOverride, key, mods);
    event.ignore();
    QApplication::sendEvent(input, &event);
    HDRSHOT_CHECK(event.isAccepted());
  };
  Fixture fixture;
  auto& widget = fixture.widget;
  int actions{}, preparations{}, focused{};
  widget.set_action_requested([&](UiCommand) { ++actions; });
  widget.set_history_requested([&](bool) { ++actions; });
  widget.set_text_input_requested([&] {
    ++preparations;
    auto* line = widget.findChild<QLineEdit*>("annotationTextEditor");
    if (line && line->hasFocus()) ++focused;
  });
  const auto line = [&] { return widget.findChild<QLineEdit*>("annotationTextEditor"); };
  const QPointF inside{160, 140};
  fixture.button("toolText")->click();
  HDRSHOT_CHECK(preparations > 0 && !line());
  send_drag(widget, {100, 100}, {440, 180});
  auto* input = line();
  auto* sizes = widget.findChild<QComboBox*>();
  HDRSHOT_CHECK(input && input->hasFocus() && focused > 0 && sizes);
  HDRSHOT_CHECK(input->inputMethodQuery(Qt::ImEnabled).toBool());
  input->insert("x");
  const auto first_cursor = input->inputMethodQuery(Qt::ImCursorRectangle).toRect();
  input->insert("abcdef");
  const auto last_cursor = input->inputMethodQuery(Qt::ImCursorRectangle).toRect();
  HDRSHOT_CHECK(first_cursor.isValid() && last_cursor.left() > first_cursor.left());
  pointer(input, QEvent::MouseButtonPress, {10, 20});
  pointer(input, QEvent::MouseMove, {170, 20});
  pointer(input, QEvent::MouseButtonRelease, {170, 20});
  HDRSHOT_CHECK(input->hasSelectedText() && widget.annotations().objects.empty());
  input->clear();
  ime(input, "zhong");
  for (auto key : {Qt::Key_Return, Qt::Key_Escape, Qt::Key_Space, Qt::Key_1,
                   Qt::Key_A, Qt::Key_R, Qt::Key_Left, Qt::Key_Backspace}) {
    claim(input, key);
    shortcut(*input, key);
    HDRSHOT_CHECK(line() == input && input->text().isEmpty() && !actions);
  }
  ime(input, "wen", QStringLiteral("中"));
  HDRSHOT_CHECK(input->text() == QStringLiteral("中"));
  fixture.button("actionSaveAs")->click();
  fixture.button("toolRectangle")->click();
  fixture.button("COLOR25C06D")->click();
  sizes->setCurrentIndex(sizes->findData(48));
  send_drag(widget, {660, 230}, {880, 330});
  HDRSHOT_CHECK(widget.findChild<QLabel*>("exportStatus")->text() == QStringLiteral("请先选词或取消组词。"));
  HDRSHOT_CHECK(line() == input && sizes->currentData().toInt() == 20);
  HDRSHOT_CHECK(fixture.button("toolText")->isChecked() && fixture.button("COLORFF4D67")->isChecked());
  HDRSHOT_CHECK(!actions && widget.annotations().objects.empty());
  // Confirmation of a candidate can precede the key's final dispatch.
  claim(input, Qt::Key_Return);
  ime(input, {}, QStringLiteral("文"));
  shortcut(*input, Qt::Key_Return);
  HDRSHOT_CHECK(input == line() && input->text() == QStringLiteral("中文") && !actions);
  for (auto* button : {fixture.button("toolArrow"), fixture.button("actionCopy"),
                       fixture.button("COLOR25C06D")}) {
    HDRSHOT_CHECK(button->focusProxy() == input);
    for (bool commit_first : {true, false}) {
      ime(input, "a");
      const auto point = button->rect().center();
      pointer(button, QEvent::MouseButtonPress, point);
      HDRSHOT_CHECK(!button->isDown());
      if (commit_first) ime(input, {}, "a");
      pointer(button, QEvent::MouseButtonRelease, point);
      if (!commit_first) ime(input, {}, "a");
      HDRSHOT_CHECK(input == line() && fixture.button("toolText")->isChecked());
      HDRSHOT_CHECK(!actions && fixture.button("COLORFF4D67")->isChecked());
    }
  }
  HDRSHOT_CHECK(input->text() == QStringLiteral("中文aaaaaa"));
  for (QWidget* target : std::array<QWidget*, 2>{&widget, sizes}) {
    HDRSHOT_CHECK(target->focusProxy() == input);
    for (bool commit_first : {true, false}) {
      ime(input, "b");
      const auto point = target->rect().center();
      pointer(target, QEvent::MouseButtonPress, point);
      HDRSHOT_CHECK(!QApplication::activePopupWidget());
      if (commit_first) ime(input, {}, "b");
      pointer(target, QEvent::MouseButtonRelease, point);
      if (!commit_first) ime(input, {}, "b");
      QApplication::processEvents();
      HDRSHOT_CHECK(line() == input && input->hasFocus() && sizes->currentData().toInt() == 20);
      HDRSHOT_CHECK(!actions && widget.annotations().objects.empty());
    }
  }
  HDRSHOT_CHECK(input->text() == QStringLiteral("中文aaaaaabbbb"));
  ime(input, "x");
  claim(input, Qt::Key_Escape);
  ime(input, {});
  shortcut(*input, Qt::Key_Escape);
  shortcut(*input, Qt::Key_Escape, {}, true);
  HDRSHOT_CHECK(input == line() && !actions);
  for (auto key : {Qt::Key_A, Qt::Key_1, Qt::Key_2, Qt::Key_3, Qt::Key_4, Qt::Key_5,
                   Qt::Key_6, Qt::Key_R}) {
    claim(input, key);
    shortcut(*input, key);
  }
  shortcut(*input, Qt::Key_R, Qt::ShiftModifier);
  claim(input, Qt::Key_C, Qt::ControlModifier); // don't touch the system clipboard
  shortcut(*input, Qt::Key_S, Qt::ControlModifier);
  shortcut(*input, Qt::Key_S, Qt::ControlModifier | Qt::AltModifier);
  HDRSHOT_CHECK(!actions && fixture.button("toolText")->isChecked());
  input->setText(QStringLiteral("中文"));
  input->insert("!");
  fixture.button("actionUndo")->click();
  HDRSHOT_CHECK(line() == input && input->text() == QStringLiteral("中文"));
  fixture.button("actionRedo")->click();
  HDRSHOT_CHECK(input->text() == QStringLiteral("中文!") && widget.annotations().objects.empty());
  shortcut(*input, Qt::Key_Z, Qt::ControlModifier);
  shortcut(*input, Qt::Key_Y, Qt::ControlModifier);
  HDRSHOT_CHECK(input->text() == QStringLiteral("中文!") && !actions);
  fixture.button("COLOR25C06D")->click();
  sizes->setCurrentIndex(sizes->findData(32));
  HDRSHOT_CHECK(widget.annotations().objects.empty());
  confirm_text(*input);
  HDRSHOT_CHECK(!line() && !actions && widget.annotations().objects.size() == 1);
  const auto original = widget.annotations().objects.front();
  HDRSHOT_CHECK(original.text == "中文!" && (std::get<TextStyle>(original.style) == TextStyle{0x25C06D, 32}));
  fixture.button("toolLine")->click();
  send_drag(widget, inside, inside);
  HDRSHOT_CHECK(!line() && widget.annotations().selected_object_id == original.id);
  const int before = preparations;
  send_button(widget, QEvent::MouseButtonPress, inside);
  HDRSHOT_CHECK(!line() && preparations > before);
  send_button(widget, QEvent::MouseButtonRelease, inside);
  input = line();
  HDRSHOT_CHECK(input && input->text() == QStringLiteral("中文!") && fixture.button("toolLine")->isChecked());
  const auto saved = widget.annotations();
  input->clear();
  confirm_text(*input);
  HDRSHOT_CHECK(!line() && widget.annotations() == saved);
  send_drag(widget, inside, inside);
  input = line();
  HDRSHOT_CHECK(input);
  input->setText("retry");
  fixture.button("COLORFFFFFF")->click();
  fixture.text_rasterizer.fail = true;
  fixture.button("toolEllipse")->click();
  HDRSHOT_CHECK(line() == input && input->text() == "retry" && widget.annotations() == saved);
  HDRSHOT_CHECK(fixture.button("toolLine")->isChecked() && fixture.button("COLORFFFFFF")->isChecked());
  fixture.text_rasterizer.fail = false;
  confirm_text(*input);
  HDRSHOT_CHECK(widget.annotations().objects.front().text == "retry");
  fixture.button("actionUndo")->click();
  HDRSHOT_CHECK(widget.annotations().objects.front() == original && widget.annotations().redo_available);
  const auto undone = widget.annotations();
  send_drag(widget, inside, inside);
  HDRSHOT_CHECK(line());
  sizes->setCurrentIndex(sizes->findData(48));
  sizes->setCurrentIndex(sizes->findData(32));
  confirm_text(*line());
  HDRSHOT_CHECK(widget.annotations() == undone);
  send_drag(widget, inside, inside);
  HDRSHOT_CHECK(line());
  line()->setText("cancel");
  shortcut(*line(), Qt::Key_Escape);
  shortcut(widget, Qt::Key_Escape, {}, true);
  HDRSHOT_CHECK(!line() && !actions && widget.annotations() == undone);
  HDRSHOT_CHECK(undone.selected_object_id == original.id && undone.undo_available && undone.redo_available);
  const auto region = widget.selection().desktop_rect;
  shortcut(widget, Qt::Key_Escape);
  shortcut(widget, Qt::Key_Escape, {}, true);
  HDRSHOT_CHECK(!actions && !widget.annotations().selected_object_id);
  HDRSHOT_CHECK(widget.annotations().objects == undone.objects && widget.selection().desktop_rect == region);
  HDRSHOT_CHECK(widget.annotations().undo_available && widget.annotations().redo_available);
  HDRSHOT_CHECK(fixture.button("toolLine")->isChecked());
  shortcut(widget, Qt::Key_Escape);
  HDRSHOT_CHECK(actions == 1);

  // A history entry may restore a non-text selection while 5 stays active.
  Fixture props;
  auto& canvas = props.widget;
  auto* values = canvas.findChild<QComboBox*>();
  props.button("toolRectangle")->click();
  send_drag(canvas, {80, 80}, {200, 180});
  send_drag(canvas, {300, 80}, {420, 180});
  props.button("toolText")->click();
  props.button("actionUndo")->click();
  HDRSHOT_CHECK(canvas.annotations().objects.size() == 1 && values->currentData().toInt() == 20);
  const auto previous = canvas.annotations();
  props.button("COLORFFFFFF")->click();
  values->setCurrentIndex(values->findData(48));
  HDRSHOT_CHECK(canvas.annotations() == previous);
  HDRSHOT_CHECK(previous.selected_object_id.has_value());
  std::vector<UiCommand> hidden_selection_actions;
  canvas.set_action_requested([&](UiCommand command) { hidden_selection_actions.push_back(command); });
  shortcut(canvas, Qt::Key_Escape);
  HDRSHOT_CHECK(hidden_selection_actions == std::vector{UiCommand::cancel_capture});
  props.button("toolBrush")->click();
  send_drag(canvas, {360, 300}, {360, 300});
  props.button("COLOR25C06D")->click();
  values->setCurrentIndex(values->findData(32));
  send_drag(canvas, {420, 300}, {420, 300});
  HDRSHOT_CHECK((std::get<BrushStyle>(canvas.annotations().objects.back().style) == BrushStyle{0x25C06D, 32}));
  props.button("toolLine")->click();
  props.button("COLORFFFFFF")->click();
  values->setCurrentIndex(values->findData(6));
  send_drag(canvas, {360, 300}, {360, 300});
  HDRSHOT_CHECK(values->currentData().toInt() == 32);
  props.button("COLORFFC83D")->click();
  values->setCurrentIndex(values->findData(24));
  send_drag(canvas, {520, 200}, {650, 200});
  HDRSHOT_CHECK((std::get<ShapeStyle>(canvas.annotations().objects.back().style) == ShapeStyle{0xFFFFFF, 6}));

  props.button("toolText")->click();
  send_drag(canvas, {220, 400}, {220, 400});
  auto* draft = canvas.findChild<QLineEdit*>("annotationTextEditor");
  HDRSHOT_CHECK(draft);
  const auto snapshot = canvas.annotations();
  draft->insert("discard");
  ime(draft, "pin");
  std::vector<UiCommand> commands;
  canvas.set_action_requested([&](UiCommand command) { commands.push_back(command); });
  auto* cancel = props.button("actionCancel");
  pointer(cancel, QEvent::MouseButtonPress, cancel->rect().center());
  pointer(cancel, QEvent::MouseButtonRelease, cancel->rect().center());
  HDRSHOT_CHECK(commands == std::vector<UiCommand>{UiCommand::cancel_capture});
  HDRSHOT_CHECK(!canvas.editing_text() && canvas.annotations() == snapshot);
}
