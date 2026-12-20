#include "inference.h"
#include <QJsonArray>
#include <cmath>

namespace Pose {
namespace {
using Vec = cv::Vec3d;
using Matrix = cv::Matx33d;

struct Camera {
    Vec center{};
    Matrix rotation = Matrix(1,0,0,0,0,-1,0,1,0);
    double fx, fy, cx, cy, k1=0, k2=0, p1=0, p2=0, k3=0;
    bool calibrated = false;

    Camera(const cv::Mat& image, const QJsonObject& spec) {
        fx = fy = 1.1 * std::max(image.cols,image.rows);
        cx = image.cols*.5; cy = image.rows*.5;
        if (image.empty() || spec.isEmpty()) return;
        auto K = spec["K"].toArray(), R = spec["R"].toArray(), pos = spec["center"].toArray();
        auto size = spec["size"].toArray(), d = spec["dist"].toArray();
        const double sx = image.cols/size.at(0).toDouble(), sy = image.rows/size.at(1).toDouble();
        const double x = K.at(0).toArray().at(0).toDouble()*sx, y = K.at(1).toArray().at(1).toDouble()*sy;
        if (!std::isfinite(x+y) || x <= 0 || y <= 0 || std::abs(sx/sy-1)>.02 || pos.size()!=3 || R.size()!=3) return;
        Matrix rotationCandidate;
        for (int i=0; i<3; ++i) for (int j=0; j<3; ++j)
            rotationCandidate(i,j) = R[i].toArray().at(j).toDouble();
        if (cv::norm(rotationCandidate*rotationCandidate.t()-Matrix::eye()) > .01 || cv::determinant(rotationCandidate)<.99) return;
        rotation = rotationCandidate;
        fx=x; fy=y;
        cx = K.at(0).toArray().at(2).toDouble()*sx;
        cy = K.at(1).toArray().at(2).toDouble()*sy;
        for (int i=0; i<3; ++i) center[i] = pos[i].toDouble();
        k1=d.at(0).toDouble(); k2=d.at(1).toDouble(); p1=d.at(2).toDouble(); p2=d.at(3).toDouble(); k3=d.at(4).toDouble();
        calibrated = true;
    }
    Vec ray(cv::Point2d uv) const {
        const double u = (uv.x-cx)/fx, v = (uv.y-cy)/fy;
        double x=u, y=v;
        if (calibrated) for (int i=0; i<5; ++i) {
            const double r=x*x+y*y, radial=1+r*(k1+r*(k2+r*k3));
            const double dx = 2*p1*x*y+p2*(r+2*x*x), dy = p1*(r+2*y*y)+2*p2*x*y;
            x = (u-dx)/radial;
            y = (v-dy)/radial;
        }
        return rotation.t()*Vec(x,y,1);
    }
};

// Среднее расстояние между лучами соответствующих суставов двух людей в разных ракурсах.
double mismatch(const Camera& a, const Camera& b, const Person& p, const Person& q) {
    if (!p.score || !q.score) return .30;
    double sum=0;
    int count=0;
    for (int j=0; j<13; ++j) {
        if (std::min(p.body[j].confidence,q.body[j].confidence)<.25) continue;
        auto n = a.ray(p.body[j].uv).cross(b.ray(q.body[j].uv));
        if (cv::norm(n)<.05) continue;
        sum += std::abs(n.dot(a.center-b.center))/cv::norm(n);
        ++count;
    }
    return count>=3 ? sum/count : .30;
}

// Минимизируем сумму квадратов расстояний до лучей. Почти параллельные лучи глубину не определяют.
bool triangulate(const std::vector<Camera>& cams, const Observations& obs, int id, int j, Vec& point) {
    Matrix A = Matrix::zeros();
    Vec b{};
    int count=0;
    for (int i=0; i<Views; ++i) {
        const auto& m = obs[i][id].body[j];
        if (!cams[i].calibrated || m.confidence<.25) continue;
        Vec ray = cv::normalize(cams[i].ray(m.uv));
        Matrix weight = (Matrix::eye() - ray*ray.t())*m.confidence;
        A += weight;
        b += weight*cams[i].center;
        ++count;
    }
    if (count < 2 || !(cv::determinant(A)>.003)) return false;
    point = A.inv()*b;
    for (int i=0; i<Views; ++i) {
        const auto& m = obs[i][id].body[j];
        if (!cams[i].calibrated || m.confidence<.25) continue;
        auto delta = point-cams[i].center;
        double depth = (cams[i].rotation*delta)[2];
        if (!(depth>.1 && depth<100) || cv::norm(delta/depth-cams[i].ray(m.uv))>.045) return false;
    }
    return true;
}
}

QJsonObject estimate(Inference& engine, const Images& frames, const QJsonObject& request) {
    const auto rig = request["rig"].toArray();
    const auto heights = request["heights"].toArray();
    auto obs = engine.detect(frames, request["time"].toDouble()*1e-6, request["reset"].toBool());
    int ref = std::clamp(request["ref"].toInt(),0,Views-1);
    std::vector<Camera> cams;
    int active=-1, calibrated=0;
    for (int i=0; i<Views; ++i) {
        cams.emplace_back(frames[i],rig.at(i).toObject());
        if (frames[i].empty()) continue;
        if (active<0 || (cams[i].calibrated && !calibrated)) active=i;
        calibrated += cams[i].calibrated;
    }
    if (active<0) throw std::runtime_error("Empty frame set");
    if (frames[ref].empty() || (calibrated && !cams[ref].calibrated)) ref=active;
    if (calibrated>=2) for (int i=0; i<Views; ++i) {
        if (i==ref || !cams[i].calibrated) continue;
        auto cost = [&](int a,int b) { return mismatch(cams[ref],cams[i],obs[ref][a],obs[i][b]); };
        if (cost(0,1)+cost(1,0)<cost(0,0)+cost(1,1)) std::swap(obs[i][0],obs[i][1]);
        for (int id=0; id<2; ++id) if (cost(id,id)>.20 && obs[ref][id].score) {
            // Отдельное 2D-наблюдение сохраняем. Оно не подтверждает точку в общей сцене.
            for (auto& j : obs[i][id].body) j.confidence = -j.confidence;
        }
    }
    QJsonArray views, people;
    for (auto& pair : obs) {
        QJsonArray view;
        for (auto& p : pair) {
            QJsonArray joints;
            if (p.score) for (const auto& j : p.body) joints.append(QJsonArray{j.uv.x,j.uv.y,std::abs(j.confidence)});
            view.append(joints);
        }
        views.append(view);
    }
    int triangulated=0;
    for (int id=0; id<2; ++id) {
        QJsonArray skeleton;
        const auto& p = obs[ref][id];
        if (!p.score) { people.append(skeleton); continue; }
        auto dz = engine.depth(frames[ref], p);
        const auto& camera = cams[ref];
        const double height = std::clamp(heights.at(id).toDouble(170.),60.,250.)*.01;
        double root = height*camera.fy/p.height;
        Vec points[13]{};
        bool valid[13]{};
        double anchors=0;
        int n=0;
        for (int j=0; j<13; ++j) {
            dz[j] *= height/1.70;
            if (calibrated<2 || !triangulate(cams,obs,id,j,points[j])) continue;
            valid[j]=true;
            ++triangulated;
            if (j==1 || j==2 || j==7 || j==8) {
                anchors += (camera.rotation*(points[j]-camera.center))[2]-dz[j];
                ++n;
            }
        }
        if (n) root=anchors/n;
        for (int j=0; j<13; ++j) {
            if (!valid[j]) points[j] = camera.center + camera.ray(p.body[j].uv)*(root+dz[j]);
            auto& v=points[j];
            skeleton.append(QJsonArray{v[0],v[1],v[2],valid[j]?2:int(p.body[j].confidence>=.25)});
        }
        people.append(skeleton);
    }
    return {{"views",views},{"people",people},{"ref",ref},{"triangulated",triangulated},{"calibrated",calibrated}};
}
}
