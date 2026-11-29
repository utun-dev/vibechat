/* Модальный диалог имени, типа и начальных прав группы, только GUI-поток.
 * Поле ограничено 128 единицами UTF-16, пустое после trim имя не принимается.
 * Создание канала/выдача ID остаются вызывающему коду; reject не запускает никаких действий ядра. */
#pragma once

#include <QDialog>
#include <QLineEdit>

class QComboBox;
struct chat_initial_policy;
class CreateGroupDialog : public QDialog {
    Q_OBJECT
public:
    explicit CreateGroupDialog(QWidget* parent = nullptr);

    QString groupType() const;
    QString groupName() const; // Текущее имя с trim по краям; проверять результат диалога перед использованием.
    chat_initial_policy initialPolicy() const; // Скопированный выбор для запроса ядру; Kanban возвращает нули.

private:
    QComboBox* m_type;
    QComboBox *m_writers, *m_inviters;
    QLineEdit* m_nameEdit; // Дочернее поле имени, освобождается Qt вместе с диалогом.
};
