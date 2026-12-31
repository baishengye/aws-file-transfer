#import "ProbeController.h"
#import "ManualTransfer.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

static NSString *ReadableBytes(double count) {
    if (count < 1024) return [NSString stringWithFormat:@"%.0f B", count];
    if (count < 1048576) return [NSString stringWithFormat:@"%.1f KiB", count / 1024];
    return [NSString stringWithFormat:@"%.2f MiB", count / 1048576];
}

static UILabel *Label(NSString *text, UIFontTextStyle style, UIColor *color) {
    UILabel *label = [UILabel new];
    label.text = text;
    label.font = [UIFont preferredFontForTextStyle:style];
    label.adjustsFontForContentSizeCategory = YES;
    label.textColor = color;
    label.numberOfLines = 0;
    return label;
}

static UIStackView *Group(NSArray<UIView *> *views) {
    UIStackView *group = [[UIStackView alloc] initWithArrangedSubviews:views];
    group.axis = UILayoutConstraintAxisVertical;
    group.spacing = 12;
    group.layoutMarginsRelativeArrangement = YES;
    group.directionalLayoutMargins = NSDirectionalEdgeInsetsMake(16, 16, 18, 16);
    group.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
    group.layer.cornerRadius = 18;
    return group;
}

@implementation ProbeController {
    dispatch_queue_t _worker;
    ManualTransfer *_session;
    UISegmentedControl *_service;
    UILabel *_notice, *_file, *_stage, *_detail, *_sent, *_received, *_speed;
    UIProgressView *_up, *_down;
    UIButton *_pick, *_generate, *_start, *_reset;
}

- (UIButton *)button:(NSString *)title action:(SEL)action primary:(BOOL)primary {
    UIButtonConfiguration *config = primary ? UIButtonConfiguration.filledButtonConfiguration :
                                               UIButtonConfiguration.tintedButtonConfiguration;
    config.title = title;
    config.cornerStyle = UIButtonConfigurationCornerStyleMedium;
    UIButton *button = [UIButton buttonWithConfiguration:config primaryAction:nil];
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    [button.heightAnchor constraintGreaterThanOrEqualToConstant:46].active = YES;
    return button;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    _worker = dispatch_queue_create("io.awsft.iosprobe.manual", DISPATCH_QUEUE_SERIAL);
    self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;
    UIColor *ink = UIColor.labelColor, *muted = UIColor.secondaryLabelColor;
    _service = [[UISegmentedControl alloc] initWithItems:@[@"MinIO Play", @"Mac 本地"]];
    _service.selectedSegmentIndex = 0;
    [_service addTarget:self action:@selector(route) forControlEvents:UIControlEventValueChanged];
    _notice = Label(@"", UIFontTextStyleSubheadline, UIColor.systemOrangeColor);
    [self route];

    _file = Label(@"尚未选择文件", UIFontTextStyleHeadline, ink);
    _file.numberOfLines = 2;
    _file.lineBreakMode = NSLineBreakByTruncatingMiddle;
    _pick = [self button:@"选择文件" action:@selector(pick) primary:NO];
    _generate = [self button:@"生成示例" action:@selector(generate) primary:NO];
    UIStackView *buttons = [[UIStackView alloc] initWithArrangedSubviews:@[_pick, _generate]];
    buttons.distribution = UIStackViewDistributionFillEqually;
    buttons.spacing = 12;
    UILabel *hint = Label(@"只读打开本地文件，或生成 13 MiB 示例。", UIFontTextStyleFootnote, muted);

    _stage = Label(@"等待选择文件", UIFontTextStyleTitle3, ink);
    _detail = Label(@"", UIFontTextStyleSubheadline, muted);
    _sent = Label(@"上传    0%", UIFontTextStyleSubheadline, ink);
    _received = Label(@"下载    0%", UIFontTextStyleSubheadline, ink);
    _speed = Label(@"传输时显示平均速度和预计剩余时间", UIFontTextStyleFootnote, muted);
    _up = [UIProgressView new];
    _down = [UIProgressView new];
    _down.progressTintColor = UIColor.systemTealColor;
    _start = [self button:@"开始上传" action:@selector(start) primary:YES];
    _reset = [self button:@"清理并重置" action:@selector(reset) primary:NO];
    // GUI 验证可仅按控件标识读取状态，无需采集文件名、完整页面或截图。
    _service.accessibilityIdentifier = @"manualService";
    _pick.accessibilityIdentifier = @"manualSelect";
    _generate.accessibilityIdentifier = @"manualGenerate";
    _stage.accessibilityIdentifier = @"manualStatus";
    _sent.accessibilityIdentifier = @"manualUploadBytes";
    _received.accessibilityIdentifier = @"manualDownloadBytes";
    _up.accessibilityIdentifier = @"manualUploadBar";
    _down.accessibilityIdentifier = @"manualDownloadBar";
    _detail.accessibilityIdentifier = @"manualResult";
    _start.accessibilityIdentifier = @"manualTransfer";
    _reset.accessibilityIdentifier = @"manualReset";
    UILabel *title = Label(@"S3 文件传输", UIFontTextStyleLargeTitle, ink);
    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[
        title, Group(@[_service, _notice]), Group(@[_file, hint, buttons]),
        Group(@[_stage, _sent, _up, _received, _down, _speed, _detail]), _start, _reset
    ]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 14;
    UIScrollView *scroll = [UIScrollView new];
    [self.view addSubview:scroll];
    [scroll addSubview:stack];
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    scroll.translatesAutoresizingMaskIntoConstraints = NO;
    UILayoutGuide *safe = self.view.safeAreaLayoutGuide, *content = scroll.contentLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [scroll.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor],
        [scroll.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor],
        [scroll.topAnchor constraintEqualToAnchor:safe.topAnchor],
        [scroll.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor],
        [stack.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:18],
        [stack.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-18],
        [stack.topAnchor constraintEqualToAnchor:content.topAnchor constant:16],
        [stack.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-24],
        [stack.widthAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.widthAnchor constant:-36]
    ]];
    [self busy:NO];
}

- (void)route {
    BOOL play = _service.selectedSegmentIndex == 0;
    _notice.text = play ? @"play.min.io 为公共服务。上传内容将公开，请只用可公开的测试文件。" :
                          @"连接 127.0.0.1:19640，请先在 Mac 启动临时 RustFS 服务。";
    _notice.textColor = play ? UIColor.systemOrangeColor : UIColor.secondaryLabelColor;
}

- (void)busy:(BOOL)busy {
    _service.enabled = _pick.enabled = _generate.enabled = !busy && !_session;
    _detail.hidden = _detail.text.length == 0;
    _reset.hidden = !_session;
    _reset.enabled = !busy;
    _start.hidden = _session.verified || _session.cleanupPending;
    _start.enabled = !busy && _session != nil && !_start.hidden;
    UIButtonConfiguration *reset = _reset.configuration;
    reset.title = _session.cleanupPending ? @"重试清理" : _session.verified ? @"再测一次" : @"清理并重置";
    _reset.configuration = reset;
    UIButtonConfiguration *start = _start.configuration;
    start.title = _session.uncertain ? @"核实上传结果" : _session.uploaded ? @"下载并校验" : @"开始上传";
    _start.configuration = start;
}

- (void)pick {
    UIDocumentPickerViewController *picker =
        [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[UTTypeData] asCopy:NO];
    picker.delegate = self;
    [self presentViewController:picker animated:YES completion:nil];
}

- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    if (urls.firstObject) [self prepare:urls.firstObject];
}

- (void)generate {
    [self prepare:nil];
}

- (void)prepare:(NSURL *)source {
    _detail.text = nil;
    _stage.text = source ? @"正在检查文件" : @"正在生成示例";
    [self busy:YES];
    ManualTransfer *session = [[ManualTransfer alloc] initWithPlay:_service.selectedSegmentIndex == 0];
    dispatch_async(_worker, ^{
        BOOL ready = [session prepare:source];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (ready) {
                self->_session = session;
                self->_file.text = [NSString stringWithFormat:@"%@   ·   %@", session.name, ReadableBytes(session.length)];
                self->_stage.text = @"准备上传";
            } else {
                self->_stage.text = @"文件准备失败";
                self->_detail.text = @"请检查空间，选择可随机读取的非空本地文件。";
                if (session.cleanupPending) self->_session = session;
            }
            [self busy:NO];
        });
    });
}

- (void)progress:(BOOL)upload value:(int64_t)bytes total:(int64_t)total speed:(double)speed {
    if (bytes < 0) return;
    double ratio = total > 0 ? (double)bytes / total : 0;
    UIProgressView *bar = upload ? _up : _down;
    UILabel *label = upload ? _sent : _received;
    bar.progress = (float)ratio;
    label.text = [NSString stringWithFormat:@"%@    %d%%    %@ / %@",
                  upload ? @"上传" : @"下载", (int)(ratio * 100), ReadableBytes(bytes), ReadableBytes(total)];
    if (speed > 0) {
        _speed.text = bytes < total ? [NSString stringWithFormat:@"平均 %@/s    预计还需 %.0f 秒",
                                      ReadableBytes(speed), ceil((total - bytes) / speed)] :
                                      [NSString stringWithFormat:@"平均 %@/s", ReadableBytes(speed)];
    } else if (bytes < total) {
        // 在途字节可能随重试回退，不继续展示上一次采样的速度。
        _speed.text = @"等待传输数据";
    }
}

- (void)start {
    ManualTransfer *session = _session;
    BOOL upload = !session.uploaded;
    int64_t total = session.length;
    _stage.text = upload ? @"正在核对原文件" : @"正在申请临时凭证";
    _detail.text = nil;
    _speed.text = @"等待传输数据";
    [self busy:YES];

    // 只把可显示的快照切回主线程。串行操作执行完后再开放下一次点击。
    ManualUpdate update = ^(NSString *status, int64_t bytes, double speed) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_stage.text = status;
            [self progress:upload value:bytes total:total speed:speed];
        });
    };
    dispatch_async(_worker, ^{
        NSString *issue = upload ? [session upload:update] : [session download:update];
        dispatch_async(dispatch_get_main_queue(), ^{
            BOOL success = upload ? session.uploaded : session.verified;
            if (success) {
                [self progress:upload value:total total:total speed:-1];
                self->_stage.text = upload ? @"上传成功" : @"SHA-256 校验通过";
            } else {
                self->_stage.text = session.uncertain ? @"上传待核实" : upload ? @"上传未完成" : @"下载校验未完成";
            }
            self->_detail.text = issue ?: (upload ? @"下载后会核对文件内容并清理。" :
                                                     @"下载内容与原文件一致，本轮临时数据已清理。");
            [self busy:NO];
        });
    });
}

- (void)reset {
    _stage.text = @"正在清理";
    _detail.text = nil;
    [self busy:YES];
    ManualTransfer *session = _session;
    dispatch_async(_worker, ^{
        BOOL clean = [session cleanup];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (clean) {
                self->_session = nil;
                self->_file.text = @"尚未选择文件";
                self->_stage.text = @"等待选择文件";
                self->_up.progress = self->_down.progress = 0;
                self->_sent.text = @"上传    0%";
                self->_received.text = @"下载    0%";
                self->_speed.text = @"传输时显示平均速度和预计剩余时间";
            } else {
                self->_stage.text = @"等待清理";
                self->_detail.text = @"临时数据可能仍然保留，请检查网络并重试清理。";
            }
            [self busy:NO];
        });
    });
}
@end
