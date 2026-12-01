#pragma once
#include "Model.h"
#include <QWidget>
#include <vtkPolyData.h>
#include <vtkSmartPointer.h>

namespace rt::model {
// 将可显示的几何与原始数据集分开保存。pieces 保存各分块，axes 保存跟踪姿态坐标轴，
// 计数项解释视图省略的内容。
struct Display {
    std::vector<vtkSmartPointer<vtkPolyData>> pieces;
    vtkSmartPointer<vtkPolyData> axes;
    qint64 hiddenPoints = 0;
    qint64 invalidPoses = 0;
};

Display makeDisplay(const Dataset &, const Task &);

// 管理 Qt 窗口中的 VTK 场景、相机及显示方式。更新视图时仍可持有原始快照供属性选择。
class Scene final : public QWidget {
  public:
    explicit Scene(QWidget *parent = nullptr);
    ~Scene() override;
    void showData(const Display &, Snapshot, bool live = false);
    void select(int field, int representation);
    void setPointSize(int);
    void reset();
    double cameraDistance() const;
    void render();
    void resetTiming();
    QJsonObject timingReport() const;

  protected:
    void showEvent(QShowEvent *) override;

  private:
    struct Impl;
    std::unique_ptr<Impl> p;
};
} // 命名空间 rt::model 结束
