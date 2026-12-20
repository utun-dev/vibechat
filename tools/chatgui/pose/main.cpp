/* Изолированный процесс распознавания. Строка JSON, за ней ровно w*h*3/2 байт NV12 на каждый
 * непустой слот по порядку. Следующий набор GUI отправляет только после одной строки ответа. */
#include "inference.h"
#include <QCoreApplication>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <gpu.h>
#include <opencv2/imgproc.hpp>
#include <cstdio>
#include <iostream>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

static void reply(const QJsonObject& response) {
    std::cout << QJsonDocument(response).toJson(QJsonDocument::Compact).constData() << std::endl;
}

int main(int argc, char** argv) {
    QCoreApplication app(argc,argv);
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    try {
        if (!QDir::setCurrent(app.applicationDirPath()+"/pose-data")) throw std::runtime_error("Missing pose-data");
        cv::setNumThreads(1);
        int device = -1;
        if (!app.arguments().contains("--cpu") && ncnn::create_gpu_instance() == 0) {
            for (int i = 0; i < ncnn::get_gpu_count(); ++i) {
                const auto type = ncnn::get_gpu_info(i).type();
                if (type == 0) { device = i; break; }
                if (type == 1 && device < 0) device = i;
            }
        }
        QString backend = "CPU";
        if (device >= 0) backend = QStringLiteral("Vulkan · ") + QString::fromUtf8(ncnn::get_gpu_info(device).device_name());
        std::cerr << "Pose " POSE_PROFILE " detector=" << backend.toStdString() << " decoder + Heavy=ORT CPU" << std::endl;
        Pose::Inference engine(device);
        reply({{"backend", backend}, {"profile", POSE_PROFILE}});
        std::string line;
        while (std::getline(std::cin,line)) {
            const auto request = QJsonDocument::fromJson(QByteArray::fromStdString(line)).object();
            const auto sizes = request["sizes"].toArray();
            if (sizes.size() != Pose::Views) throw std::runtime_error("Invalid camera count");
            Pose::Images images;
            for (int i=0; i<Pose::Views; ++i) {
                const auto size = sizes[i].toArray();
                if (size.isEmpty()) continue;
                int w = size.at(0).toInt(), h = size.at(1).toInt();
                if (w < 2 || h < 2 || w > Pose::MaxSide || h > Pose::MaxSide || (w|h)&1)
                    throw std::runtime_error("Invalid camera dimensions");
                cv::Mat nv12(h*3/2,w,CV_8UC1);
                if (!std::cin.read(reinterpret_cast<char*>(nv12.data), w*h*3/2)) throw std::runtime_error("Incomplete NV12 frame");
                cv::cvtColor(nv12,images[i],cv::COLOR_YUV2BGR_NV12);
            }
            reply(Pose::estimate(engine,images,request));
        }
    } catch (const std::exception& e) {
        std::cerr << "Pose failed: " << e.what() << std::endl;
        return 1;
    }
    return 0;
}
