/** 任务的只读快照。字节数采用十进制字符串，保留 64 位整数精度。 */
export interface TransferSnapshot {
  /** 当前 scope 内的稳定任务 ID，供宿主幂等处理业务结果。 */
  readonly taskId: string;
  /** 创建任务时关联的业务资源标识。 */
  readonly resourceId: string;
  /** 任务成功时记录的结果标识，尚无结果时为空字符串。 */
  readonly resultId: string;
  /** 传输方向，upload 表示上传，download 表示下载。 */
  readonly direction: 'upload' | 'download';
  /** 用户希望任务运行、暂停或取消的意图，实际执行阶段见 phase。 */
  readonly intent: 'run' | 'pause' | 'cancel';
  /** 持久化阶段，依次表示活动、正在合并上传或发布下载文件、已成功。仅活动阶段允许修改意图。 */
  readonly phase: 'active' | 'finalizing' | 'succeeded';
  /** 任务的总字节数，十进制。 */
  readonly totalBytes: string;
  /** 已持久确认的字节数，十进制，不含在途数据。 */
  readonly confirmedBytes: string;
  /** 为 true 时，宿主仍需处理成功结果并调用 acknowledge。 */
  readonly pendingAck: boolean;
}
/**
 * 异步读取任务快照。
 * @param directory 应用私有目录绝对路径。
 * @param scope 创建任务时的隔离范围标识，最多 100 个 UTF-8 字节。
 * @param taskId 任务 ID。
 * @returns Promise 返回快照，任务不存在时以 FT_NOT_FOUND 拒绝。
 */
export const get: (directory: string, scope: string, taskId: string) => Promise<TransferSnapshot>;
/**
 * 保存暂停意图并保留已确认进度，可重复暂停。
 * @param directory 应用私有目录绝对路径。
 * @param scope 创建任务时的隔离范围标识。
 * @param taskId 任务 ID。
 * @returns 写入后 Promise 完成。任务不存在时以 FT_NOT_FOUND 拒绝，状态冲突时以 FT_CONFLICT 拒绝。
 */
export const pause: (directory: string, scope: string, taskId: string) => Promise<void>;
/**
 * 允许运行，宿主需另行发起上传或下载。重复恢复不会重置进度。
 * @param directory 应用私有目录绝对路径。
 * @param scope 创建任务时的隔离范围标识。
 * @param taskId 任务 ID。
 * @returns 写入后 Promise 完成。任务不存在时以 FT_NOT_FOUND 拒绝，取消后恢复或状态冲突时以 FT_CONFLICT 拒绝。
 */
export const resume: (directory: string, scope: string, taskId: string) => Promise<void>;
/**
 * 保存不可恢复的取消意图，可重复取消。上传会话或下载临时文件需另行清理。
 * @param directory 应用私有目录绝对路径。
 * @param scope 创建任务时的隔离范围标识。
 * @param taskId 任务 ID。
 * @returns 写入后 Promise 完成。任务不存在时以 FT_NOT_FOUND 拒绝，状态冲突时以 FT_CONFLICT 拒绝。
 */
export const cancel: (directory: string, scope: string, taskId: string) => Promise<void>;
/**
 * 查询已成功且未确认的任务，不修改任务状态。
 * @param directory 应用私有目录绝对路径。
 * @param scope 创建任务时的隔离范围标识。
 * @returns Promise 返回任务 ID 数组，存储访问失败时以 FT_STORAGE_ERROR 拒绝。
 */
export const pending: (directory: string, scope: string) => Promise<string[]>;
/**
 * 查询本作用域中运行、暂停、正在合并或发布，以及取消后仍待清理的任务，不改变任务状态。
 * @param directory 应用私有目录绝对路径。
 * @param scope 创建任务时的隔离范围标识。
 * @returns Promise 返回按升序排列的任务 ID 数组，无匹配项时返回空数组。存储访问失败时以 FT_STORAGE_ERROR 拒绝。
 */
export const unfinished: (directory: string, scope: string) => Promise<string[]>;
/**
 * 宿主保存业务结果后确认，可对同一成功任务重复调用。
 * @param directory 应用私有目录绝对路径。
 * @param scope 创建任务时的隔离范围标识。
 * @param taskId 待确认的任务 ID。
 * @returns Promise 在确认后完成，任务不存在或尚未成功时以 FT_CONFLICT 拒绝。
 */
export const acknowledge: (directory: string, scope: string, taskId: string) => Promise<void>;

/** 等待日志中的任务，按首次入队顺序列出。不会保存临时授权、URI 或文件描述符。 */
export interface QueueRecord {
  /** 任务所属 scope 内的稳定标识。 */
  readonly taskId: string;
  /** 文件传输方向。 */
  readonly direction: 'upload' | 'download';
  /** 恢复时是否应保持暂停。 */
  readonly paused: boolean;
}

export const queueList: (directory: string, scope: string) => Promise<QueueRecord[]>;
export const queueAdd: (directory: string, scope: string, taskId: string, direction: string,
  paused: boolean) => Promise<void>;
export const queuePause: (directory: string, scope: string, taskId: string, paused: boolean) => Promise<void>;
export const queueRemove: (directory: string, scope: string, taskId: string) => Promise<void>;
